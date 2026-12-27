// ============================================================================
// liveplay/core/project_state.hpp
// ----------------------------------------------------------------------------
// The master state holder. Owns the high-level project document — cue list,
// cue metadata, mixer channel layout, routing matrix, master-bus device
// assignments — and provides JSON serialisation/deserialisation. The
// AudioEngine remains the authoritative source for *audio* state (what's
// currently playing, real-time meter values); ProjectState owns the
// *project document* (what cues exist, how they're wired up).
//
// On load(), the ProjectState walks the document and instructs the
// AudioEngine to mirror it (load cues, create mixer channels, wire routes).
//
// Legacy compatibility:
//   * `.liveplay` JSON projects from the 1.x client are accepted by load().
//     The translator maps the old "stereo file → mono speaker pair" routing
//     to the new matrix:  L→(default-device, hwCh 0), R→(default-device, hwCh 1).
//   * If the document already has a "v2" routing block (new schema), it's
//     used as-is.
// ============================================================================
#pragma once

#include "liveplay/audio/engine.hpp"
#include "liveplay/audio/types.hpp"
#include "liveplay/core/duck_ledger.hpp"
#include "liveplay/core/output_map.hpp"
#include "liveplay/core/remote_levels.hpp"
#include "liveplay/events/events.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace liveplay::core {

using json = nlohmann::json;

struct CueMeta {
    audio::CueId             id;
    std::string              display_name;
    std::filesystem::path    file_path;
    std::string              artist;          // populated by TagLib (M4)
    std::string              title;           // populated by TagLib (M4)
    double                   duration_seconds = 0.0;
    float                    gain_db          = 0.0f;
    std::chrono::milliseconds fade_in_ms  {0};
    std::chrono::milliseconds fade_out_ms {0};
    bool                     ltc_enabled = false;
    int                      ltc_frame_rate_index = 4;     // 30 fps
    std::chrono::nanoseconds ltc_offset_ns{0};
    std::string              ltc_start_timecode{"00:00:00:00"};
};

struct MixerChannelMeta {
    audio::MixerChannelId id;
    std::string           display_name;
    float                 gain_db = 0.0f;
    bool                  muted   = false;
    // Was `soloed`. Solo is gone (§2.4); documents that recorded it load their
    // value into this field and are written back as `pfl`.
    bool                  pfl     = false;
};

// ---------------------------------------------------------------------------
// Buses. A bus is the user-facing name for an engine mixer strip: items and
// groups are assigned to one, and the bus alone decides where that audio goes.
// Definitions live in the project document and are materialised onto engine
// mixer channels on load.
//
// Where a bus feeds is always expressed logically — either another bus or a
// *named* output like "FOH". The name→hardware binding lives on the server,
// never in the document, so a show stays portable between venues. See
// BUS_ARCHITECTURE.md.
//
// There is no "master" kind any more (D25). The house is an ordinary bus
// carrying the master ROLE; a sub-mix reaches it with a bus→bus output like
// any other, and the master bus itself sends to a logical output. Documents
// written with output.type "master" are migrated on load; the API still
// accepts the word on PATCH/POST for one release and maps it to bus→master.
// ---------------------------------------------------------------------------
enum class BusOutputKind {
    Bus,      // submix feeding another bus
    Output,   // direct to a named logical output
    // Nowhere. The bus has no output edge at all, and whatever leaves it
    // leaves by its aux sends (M1) or not at all.
    //
    // This is a real topology, not a broken one: a stem that feeds three
    // destinations at three different post-fader levels and belongs at unity
    // in none of them has nothing to put in `output`, and before this existed
    // the only way to express it was to point the output at a bus that did not
    // want it. A role holder may never be None — the master bus IS the house
    // and the preview bus IS the phones, so both must reach hardware (D25).
    None,
};

// The strip's tone controls, as the project stores them.
//
// There is no separate in/out switch for the filters. A high-pass parked at
// the bottom of its range and a low-pass parked at the top are out of circuit,
// which is what the knob's origin already means on the surface and what a
// console's "park it and forget it" position does. It also removes a control
// that could disagree with the knob beside it.
struct BusFilter {
    float freq_hz = 0.0f;    // 0 = never set; falls back to the parked value
    float q       = 0.70710678f;
};

// One EQ band. The two middle bands are always bells; the outer two can be
// switched to shelves, which is the conventional four-band console layout.
//
// A band sitting at 0 dB is out of circuit, for the same reason a parked
// filter is: both a peaking section and a shelf are identities at unity gain,
// so running one would cost arithmetic to achieve nothing and four flat bands
// on every strip must not colour the desk.
//
// `q` and `slope` are separate fields because they are different quantities —
// the width of a bell versus the steepness of a shelf's transition — with
// barely overlapping useful ranges. One shared field would mean switching a
// band to shelf and back silently changed the bell, which is the same thing
// the section bypasses exist to avoid.
//
// Since 2.5 a band says what shape it is (`type`), and there may be up to
// kBusEqBands of them. The pre-2.5 document had exactly four bands and a bare
// `shelf` flag whose END followed from position (band 0 low, band 3 high);
// that flag is still read, with that meaning, so an older client or document
// keeps working — see merge_bus_dsp.
//
// A band's slot is its identity for its whole life. Deleting a band switches
// it off (`on: false`) rather than removing it from the middle of the list,
// because shifting the bands after it would ramp each one from its neighbour's
// filter into its own — an audible morph for an edit that touched none of
// them. Trailing switched-off bands are trimmed.
enum class BusEqType : std::uint8_t { Bell, LowShelf, HighShelf, LowCut, HighCut, Notch };

struct BusEqBand {
    float     freq_hz = 1000.0f;
    float     gain_db = 0.0f;
    float     q       = 1.0f;
    float     slope   = 1.0f;    // shelf steepness; 1 is the steepest without peaking
    BusEqType type    = BusEqType::Bell;
    bool      on      = true;    // false = deleted (the slot is kept, see above)
};

// Capacity, matching the engine's (audio::kEqBands).
inline constexpr std::size_t kBusEqBands = 32;
// The pre-2.5 layout, whose band positions still give the legacy `shelf`
// flag its meaning.
inline constexpr std::size_t kLegacyEqBands = 4;

// The expander / gate, as the project stores it. Defaults match what the
// surface shows so a fresh bus does not look pre-adjusted.
struct BusGate {
    float threshold_db = -40.0f;
    float ratio        = 2.0f;
    float range_db     = -20.0f;
    float attack_ms    = 1.0f;
    float hold_ms      = 10.0f;
    float release_ms   = 100.0f;
};

// The compressor / limiter, as the project stores it. Defaults match what the
// surface shows so a fresh bus does not look pre-adjusted.
//
// `attack` clamps down and `release` recovers — the opposite sense to BusGate's
// pair of the same name, which is why they are separate structs rather than one
// shared "dynamics" record.
struct BusComp {
    float threshold_db = -18.0f;
    float ratio        = 4.0f;
    float makeup_db    = 0.0f;
    float attack_ms    = 10.0f;
    float knee_db      = 6.0f;
    float release_ms   = 200.0f;
};

// Stereo image width, as the project stores it.
//
// No in/out switch, for the same reason the filters have none: width 1 with the
// bass-mono filter parked at the bottom of its travel IS out of circuit, and a
// switch that could disagree with the knob beside it would be one control too
// many. Ignored entirely on a mono bus, which has no image to widen.
struct BusWidth {
    float width        = 1.0f;    // 0 mono .. 1 unity .. 2 wide
    float bass_mono_hz = 20.0f;   // parked at the bottom: out of circuit
    float bass_mono_q  = 0.70710678f;
};

struct BusDsp {
    // Section bypass. Separate from a band being flat: bypass takes the whole
    // section out in one press and, crucially, PUTS IT BACK exactly as it was.
    // Zeroing four gains to compare against flat loses the settings you were
    // comparing, which is the entire reason a desk has an in/out button per
    // section rather than expecting you to undo your way back.
    bool      eq_enabled  = true;
    bool      dyn_enabled = true;
    // Whether each processor is in circuit at all. Separate from the section
    // bypass, so a strip can run the compressor with the gate out — which is
    // the common case on a bus.
    bool      gate_on     = false;
    bool      comp_on     = false;
    BusGate   gate;
    BusComp   comp;
    BusWidth  width;
    BusFilter hpf{20.0f};       // parked at the bottom: out of circuit
    BusFilter lpf{20000.0f};    // parked at the top: out of circuit
    // Conventional four-band starting layout, matching what the surface shows.
    std::vector<BusEqBand> eq{
        {100.0f,   0.0f, 0.7f},
        {500.0f,   0.0f, 1.0f},
        {2500.0f,  0.0f, 1.0f},
        {10000.0f, 0.0f, 0.7f},
    };
};

// Where the filters sit when they are doing nothing. Shared with the client,
// which draws the same parked positions on its knobs.
inline constexpr float kHpfParkedHz = 20.0f;
inline constexpr float kLpfParkedHz = 20000.0f;

// Merge a JSON "dsp" object into a BusDsp, leaving anything it does not
// mention alone. One implementation because four callers need exactly this —
// loading a document, patching a bus, the live drag endpoint, and the REST
// list — and a partial update has to be partial in all of them.
void merge_bus_dsp(const json& src, BusDsp& out);
json bus_dsp_to_json(const BusDsp& d);
// The wire names of BusEqType ("bell", "lowShelf", ...). Unknown -> fallback.
const char* eq_type_name(BusEqType t);
BusEqType   eq_type_from_string(const std::string& s, BusEqType fallback);

struct BusDef {
    std::string   id;
    std::string   display_name;
    std::string   color;
    int           order      = 0;
    int           width      = 2;       // 1 = mono, 2 = stereo. See §2.5.
    float         gain_db    = 0.0f;
    bool          muted      = false;
    // Position of a MONO bus between the two lanes of a stereo destination:
    // -1 hard left, 0 centre, +1 hard right. Ignored when width == 2 — see
    // §2.5.3: pan belongs to a mono->stereo send, not to a strip, and a
    // stereo bus wants balance, which is deferred.
    float         pan        = 0.0f;
    BusDsp        dsp;
    BusOutputKind output_kind = BusOutputKind::Bus;
    std::string   output_target;        // bus id, or logical output name
    // Roles (D24). Exactly one bus in a project carries each, never the same
    // bus for both. The MASTER bus is the house: the inheritance fallback for
    // every item that names no bus, and the bus whose hardware output sits on
    // master channels 0/1 (clock device, house meters, seam detector). The
    // PREVIEW bus is where PFL and cue pre-listen land: it owns the reserved
    // master pair, carries mono-check, and nothing may be routed into it. A
    // role moves between buses; it is never dropped. Otherwise a role holder
    // is an ordinary bus — renamed, recoloured, re-routed, given DSP.
    bool          master     = false;
    bool          preview    = false;

    // Aux sends (M1). A tapped COPY of this bus into another, at its own
    // level — not to be confused with output_target above, which is where the
    // bus's whole signal goes at unity and of which there is exactly one (D5).
    // A bus may have any number of sends, including from a master-role bus: a
    // record or broadcast feed off the house is ordinary, and D27 gives that
    // bus the house pair regardless of what else it feeds.
    //
    // Absent in every document written before M1, which reads as no sends —
    // the field is additive, so this is NOT a busSchema reinterpretation the
    // way widening output_target to a list would have been.
    struct Send {
        std::string id;          // destination bus id
        float       level_db = 0.0f;
        // Where the copy is taken. Pre-fader is the foldback case: a monitor
        // send should not fall away when the house fader comes down.
        bool        pre_fader = false;
    };
    std::vector<Send> sends;
};

// The wire name of an output kind: "bus", "output" or "none". One function
// because three separate ternaries — the document writer, the compact
// snapshot and the REST view — is three places for a new kind to be written
// out as the wrong one, which is exactly what adding None would have done.
const char* output_kind_name(BusOutputKind k);

// A bus's aux sends as the document and the API both carry them. A free
// function beside bus_dsp_to_json, and for the same reason: the document
// writer and the REST view must produce the same shape, and one function is
// how they are kept from drifting.
json bus_sends_to_json(const BusDef& b);

// Version stamped into the document as top-level "busSchema" whenever the bus
// list is written back. Its presence is what tells a client round-trip of a
// bus-era project apart from a pre-bus project being pushed over the top of
// one (D11): the former omits `buses` because buses are edited through their
// own endpoints, the latter omits them because it has never heard of them.
//
// 2 (D34): roles replace the system buses. A document below 2 runs the role
// migration on load — its "main"/"monitor" buses become the master/preview
// holders and output.type "master" is rewritten (D25).
inline constexpr int kBusSchemaVersion = 2;
// The show-file format a document is at (F-08). 2.6 added playlist tabs, cart
// pages and events, and a 2.5 LivePlay that saves a 2.6 show drops them, so
// documents say they are 2.6 and later versions can tell. A pre-2.6 document
// is upgraded once on its way in (see upgrade_document in project_state.cpp).
inline constexpr const char* kDocumentVersion = "2.6.0";

// Ids of the buses synthesised when a document brings no role holder of its
// own. Ids are arbitrary — a loaded document's "main"/"monitor" keep working,
// the roles are flags — these are only what a fresh project gets.
inline constexpr const char* kMasterBusId  = "master";
inline constexpr const char* kPreviewBusId = "preview";
// Sort keys that keep the synthesised role holders out of the rail's
// numbering: the master and preview strips are pinned on the surface, not
// ordered with the rest, and a new bus takes the highest RAIL order plus one.
inline constexpr int kMasterBusOrder  = 1'000'000;
inline constexpr int kPreviewBusOrder = 1'000'001;

struct RouteSendV2 {
    audio::ChannelIndex source_channel;
    audio::MixerChannelId destination_mixer;
    float gain_db;
    // Destination strip lane (0 = L, 1 = R); kAllMixerLanes = every lane.
    // Documents written before lanes existed load as kAllMixerLanes, which
    // reproduces the old mono-bus behaviour.
    audio::ChannelIndex lane = audio::kAllMixerLanes;
};

struct MixerToMasterV2 {
    audio::MixerChannelId mixer;
    audio::MasterChannelIndex master_channel;
    float gain_db;
    // Source strip lane feeding the master; kAllMixerLanes = sum of lanes.
    audio::ChannelIndex lane = audio::kAllMixerLanes;
};

struct MasterAssignment {
    audio::MasterChannelIndex master_channel;
    audio::DeviceId device;
    audio::ChannelIndex hw_channel;
};

// Describes issues detected and fixed when loading a corrupt project.
// An HTTP event's headers as they were a moment ago (ProjectState::
// recent_event_secrets_): the connection and normalised address they were
// given for, and when.
struct RecentEventSecret {
    std::string connection;
    std::string base_url;
    std::string headers;
    std::chrono::steady_clock::time_point at;
};

struct RepairInfo {
    bool repaired = false;
    std::vector<std::string> issues;
};

// What a load / document replace had to migrate on the operator's behalf.
// A project that predates buses names no routing at all, so the server
// invents it: everything plays through Main, per-item deviceOverride values
// become real buses, and settings.defaultOutputDevice becomes Main's output.
// That is a routing decision made without asking, so it is counted here,
// logged at warn, broadcast, and returned to whoever triggered it (D12).
struct BusMigrationSummary {
    // Audio items that ended up on the master bus because the document
    // carried no bus assignments at all — i.e. the whole project, for a
    // pre-bus document.
    int  items_to_main = 0;
    // Buses synthesised from distinct legacy per-item deviceOverride values.
    int  buses_from_device_override = 0;
    // settings.defaultOutputDevice was moved onto the master bus's output.
    bool main_output_migrated = false;
    // settings.previewDevice was moved onto the preview bus's output (D28).
    // A count, for symmetry with the other tallies: 0 or 1.
    int  preview_device_migrated = 0;
    // settings.ltcDevice became settings.ltcOutput (D38) — the last device
    // name a portable document carried. 0 or 1, like previewDevice.
    int  ltc_device_migrated = 0;
    // How many of the four User-tier values (theme, playbackKeys,
    // settings.meterMode, settings.uiScrollToPlaying) the loaded document was
    // still carrying — 0 to 4. They are read as the seed for a profile that
    // has none and then dropped on the next save (U4), which means the file
    // on disk changes shape without anyone asking, so it is counted and
    // surfaced like every other migration rather than done quietly.
    int  user_prefs_migrated = 0;

    // The role migration did something (D34/D35): a busSchema < 2 document's
    // Main/Monitor became the master/preview holders, a Master-kind output
    // was rewritten, or a document lacking a role holder had one promoted or
    // synthesised.
    bool roles_migrated = false;

    // Aux sends (M1) the loaded document carried that could not stand: an
    // unknown or deleted destination, the preview bus at either end, or one
    // that would have closed a loop. The API refuses all of these before they
    // are stored, so a non-zero count means the file was hand-edited or
    // written by a build that has since been fixed.
    //
    // Counted and surfaced like every other change to the document, because it
    // IS one: audio that used to go somewhere now does not, and the operator
    // should hear that from the banner rather than from the show.
    int  sends_dropped = 0;

    bool any() const {
        return items_to_main > 0 || buses_from_device_override > 0 ||
               main_output_migrated || preview_device_migrated > 0 ||
               ltc_device_migrated > 0 || user_prefs_migrated > 0 ||
               roles_migrated || sends_dropped > 0;
    }
    json to_json() const {
        return json{
            {"itemsToMain",             items_to_main},
            {"busesFromDeviceOverride", buses_from_device_override},
            {"mainOutputMigrated",      main_output_migrated},
            {"previewDeviceMigrated",   preview_device_migrated},
            {"ltcDeviceMigrated",       ltc_device_migrated},
            {"sendsDropped",            sends_dropped},
            {"userPrefsMigrated",       user_prefs_migrated},
            {"rolesMigrated",           roles_migrated},
        };
    }
};

// Where a selection step may go (ProjectState::step_selection, F-05). At
// namespace scope: as a nested type with member initializers it could not be
// a default argument inside the class (GCC and Clang refuse it).
struct StepScope {
    bool        whole_show = false;
    std::string tab_id;
};

class ProjectState {
public:
    ProjectState(audio::AudioEngine& engine, OutputMap& outputs);
    ~ProjectState();

    // Load a project file (.liveplay JSON). Returns true on success. On
    // failure, the previous state is preserved.
    bool load(const std::filesystem::path& path);

    // Write the project document to `path`. The saved file does NOT carry
    // folderPath: the project folder is wherever the file is found, so it is
    // derived on load rather than stored (and a project mailed to another
    // machine therefore names no directory on this one).
    bool save(const std::filesystem::path& path) const;
private:
    // One save at a time: they share a temporary file.
    mutable std::mutex save_mutex_;
public:

    // Replace state from an in-memory JSON document. Same semantics as load.
    // `from_disk`: the document was read from a show file on this machine, so
    // its sealed credentials are opened. A document from a request body never
    // has them opened (R2-02): they ask for a sign-in instead.
    bool load_from_json(const json& doc, bool from_disk = false);

    // Whether `doc` is the show that is open (same showId; for a document
    // from a client that doesn't know showIds, the same saved folder and the
    // same name). Tokens may not replace the open show with another (R2-09).
    bool is_same_show(const json& doc) const;

    // Returns and clears any repair info recorded during the last load /
    // load_from_json call. The repair has already been applied in memory;
    // call save() if the caller wants to persist it.
    RepairInfo consume_repair_info();

    // Returns and clears the bus migration summary recorded by the last load /
    // load_from_json / replace_full_document. The migration has already been
    // applied to the in-memory document; the caller reports it (D12).
    BusMigrationSummary consume_bus_migration_summary();

    // Re-run validation + repair on the in-memory document and return the
    // result. Useful when the caller wants to trigger an explicit repair
    // after the fact. Does NOT save to disk.
    RepairInfo repair_project();

    // Audio items (playlist and cart-only) whose media file can't be found by
    // resolve_media_path. Each entry is { uuid, displayName, mediaFileName,
    // mediaPath }. Every client polls it (issue #80), so it never stats under
    // mutex_ and never waits long on the filesystem: the files are checked by
    // one background scan at a time, and a poll answers from the last finished
    // scan. It waits for a new one (briefly) only when that scan hasn't seen
    // some item's media yet. A stat on a dead share takes ~21 s on Windows, and
    // on an NFS hard mount it can block for good.
    json missing_media() const;

    // Relink every missing item to a file of the same name (case-insensitive)
    // found under `folder`. A match inside the project folder is referenced
    // where it is; anything else is copied into media_root() first, because a
    // project never reads media from outside its own folder. Each relink goes
    // through update_item, so the item is re-decoded. Returns
    // { relinked: [{ uuid, patch }], missing: [ ...still missing... ] }; the
    // caller broadcasts the patches. Takes mutex_ itself; never call it locked.
    json locate_missing_media(const std::filesystem::path& folder, bool recursive);

    // Serialise the engine-facing portion (cues/mixers/routing).
    json to_json() const;

    // Return the full client-side project document — items, groups, cart,
    // theme, hotkeys, settings — as last seen / mutated. Includes engine
    // state where useful (cue_id linkage). Use this in /api/project so the
    // client can render the whole project from a single GET.
    json full_document() const;

    // Lightweight header for the project: everything *except* the items
    // tree. Lets the client paint the workspace shell (theme, settings,
    // cart slots, project name) before the (potentially large) items
    // array has even started downloading. `itemCount` is the number of
    // top-level items the client can expect from /api/project/items.
    json header_document() const;

    // Return a page of top-level items in document order. `offset` and
    // `limit` are clamped to the valid range. Items are decorated with
    // their server-side `cueId` exactly as `full_document()` does, and
    // groups carry their full `children` tree (groups are usually small;
    // we don't paginate within them).
    json items_page(std::size_t offset, std::size_t limit) const;

    // Replace the full project document. The server extracts audio items
    // (uuid → file path) and re-mirrors them onto the engine. Other fields
    // are stored verbatim for the client to read back.
    //
    // `keep_live_parts` is an ordinary save of the same show (POST
    // /api/project/save with a document): the parts with their own endpoints
    // (tabs, pages, connections, cart keys) stay as the server has them, since
    // the saving client's copy may predate another client's change.
    //
    // `may_edit_connections` false (an API token, F-30, R2-09): the
    // document's eventConnections are ignored, the show's own kept, and so are
    // the events on its cues (a token runs the show; it doesn't rewire what
    // the show's cues send, or where).
    bool replace_full_document(const json& doc, bool keep_live_parts = false,
                               bool may_edit_connections = true);

    // An item's events as an API token would see them (every header value
    // masked), or null for no such item. The item routes refuse a token's
    // change to them (R2-09).
    json item_events_for_token(const std::string& uuid) const;

    // Path to the open project file (.liveplay), if any. Empty if the project
    // is in-memory only.
    std::filesystem::path project_file_path() const;
    void set_project_file_path(std::filesystem::path p);

    // Clear everything and rewind the AudioEngine to an empty graph.
    void reset();

    // Stop every background thread and drop the broadcasters. Called at
    // shutdown before the control server is destroyed, because those threads
    // report through callbacks that capture it. Safe to call more than once.
    void stop_background_work();

    // ---- High-level mutations --------------------------------------------
    // Wraps engine + state updates atomically so REST handlers can call a
    // single method.
    audio::CueId add_cue_from_file(const std::filesystem::path& file,
                                   std::string display_name = "");
    void remove_cue(const audio::CueId& id);
    void rename_cue(const audio::CueId& id, std::string new_name);
    void set_cue_gain_db(const audio::CueId& id, float db);
    void set_cue_fade_in (const audio::CueId& id, std::chrono::milliseconds d);
    void set_cue_fade_out(const audio::CueId& id, std::chrono::milliseconds d);
    void set_cue_ltc(const audio::CueId& id, bool enabled, int fps_index,
                     std::chrono::nanoseconds offset);

    // ---- Item-level operations (mirror the client's Project model) -------
    // Insert/update/remove an item in the document, and keep the engine in
    // sync for audio items. `parent_uuid` empty = top level; non-empty =
    // child of that group. `cart_only` routes the item into the document's
    // separate `cartOnlyItems` array (cart slots, not the playlist) so a
    // cart-bound cue never leaks into the playlist tree. Returns the cue_id
    // of the newly engine-loaded audio item, or empty for groups / on failure.
    //
    // The returned CueId is valid immediately, but the audio decode happens on
    // a background loader thread: adding a large or network-mounted file must
    // never stall play_item / stop / state requests (#43). The cue appears in
    // list_cues()/find_cue() straight away; the engine's PlaybackItem shows up
    // when the decode finishes. play_item() waits for a still-loading cue's own
    // decode (and only that one), so an immediate play after add still works.
    audio::CueId add_item(const json& item, const std::string& parent_uuid = "",
                          bool cart_only = false);
    bool         update_item(const std::string& uuid, const json& patch);
    bool         remove_item(const std::string& uuid);

    // Reorder a top-level / inside-group sequence. `uuids` is the desired
    // ordering of items at the target level. `parent_uuid` empty = top-level.
    bool         reorder_items(const std::vector<std::string>& uuids,
                               const std::string& parent_uuid = "");

    // Find an audio item's file path by uuid (for engine play hookups etc.).
    std::optional<std::filesystem::path> resolve_item_path(const std::string& uuid) const;
    // Find the engine cue id associated with an item uuid.
    std::optional<audio::CueId> item_to_cue_id(const std::string& uuid) const;
    // Reverse lookup: which project item (if any) owns this engine cue?
    // Used by the WS handler to route low-level play(cue_id) calls through
    // play_item() so duckingBehavior / inPoint / endBehavior take effect.
    std::optional<std::string> cue_to_item_uuid(const audio::CueId& id) const;

    // Play an item by uuid, applying its duckingBehavior to currently-playing
    // cues. Returns false if the item is not loaded into the engine.
    //   * stop-all   → stop every other playing cue (honours their fade-out)
    //   * duck-others → lower other cues' gain by duckLevel (linear)
    //   * no-ducking → leave other cues alone
    // Also honours inPoint (seeks before play) and outPoint (engine returns to
    // the same fade-out path when the playhead reaches it).
    //
    // `fade_in_override_sec` (>= 0) replaces the item's own play-fade for this
    // play only — used by the crossfade path so the incoming cue fades in over
    // the crossfade window regardless of its configured playFade. The override
    // is transient (play() captures the fade duration synchronously, so the
    // stored value is restored immediately afterward).
    // `exclude_from_ducking`, when non-empty, is a cue that this play's ducking
    // must leave untouched — used by the crossfade so the outgoing cue keeps the
    // engine-owned fade the sequencer already started instead of being hard-cut.
    bool play_item(const std::string& uuid,
                   double fade_in_override_sec = -1.0,
                   const audio::CueId& exclude_from_ducking = audio::CueId{});
    // `fade_ms`, when given, replaces the item's own manual-stop fade for this
    // one stop (0 = cut) — a controller's "stop over 8 s" (#56).
    bool stop_item(const std::string& uuid,
                   std::optional<long long> fade_ms = std::nullopt);

    // Stop every cue for the global "Stop All" command. When `fade_ms` is
    // provided it is used directly; when omitted the project-wide
    // settings.stopAllFadeMs (default 1000 ms) applies. The resolved fade wins
    // over every per-track fade-out (global fade always wins); a resolved fade
    // of 0 is an instant stop. The preview audition fades with the rest
    // unless settings.stopAllStopsPreview is false (#60).
    //
    // Events (#23): the cues it stops fire their end events only when
    // settings.stopAllFiresEvents is true (default false), and those may not
    // start or resume a cue. A Stop All that arrives while the previous one is
    // still fading out, or within kStopAllDoubleTap of an instant one (the
    // operator's double tap, from any source), is a panic instead.
    //
    // `own_fades`: each cue over its own Stop button fade, at once for one
    // that has none (a 2.5 custom action's Stop All), whatever the settings.
    void stop_all_cues(std::optional<long long> fade_ms = std::nullopt, bool panic = false,
                       bool own_fades = false);
    // The panic: every cue stops at once, and every event dies — markers
    // scheduled, jobs queued, fades events started (they stop where they are)
    // — and no stopped cue fires an end event, whatever the settings say.
    void panic() { stop_all_cues(0, true); }
    // Stop Current Cue (#87, F-36): the cue fired most recently that is still
    // sounding, playlist or cart, with its own stop fade unless `fade_ms` says
    // otherwise. One already fading out is skipped (R2-13); a paused one is
    // taken only when nothing sounds. Returns its uuid, or empty when nothing
    // is playing.
    std::string stop_current_cue(std::optional<long long> fade_ms = std::nullopt);
    // On-air item uuids, the one fired most recently first.
    std::vector<std::string> on_air_by_recency() const;
    // On-air item uuids in the order GO and Up Next consider them: the one
    // fired first first, or with settings.goContinuesFrom "latest" the one
    // fired last first (R2-08).
    std::vector<std::string> on_air_for_go() const;

    // Trigger an item by uuid: audio items go through play_item; group items
    // are dispatched per their startBehavior (play-first / play-all),
    // mirroring the client's triggerGroup() logic. The crossfade args are
    // forwarded to play_item (and to recursive group triggers).
    bool trigger_item(const std::string& uuid,
                      double fade_in_override_sec = -1.0,
                      const audio::CueId& exclude_from_ducking = audio::CueId{});

    // Resolve an index path (array of child indices) to an item uuid,
    // descending into group `children` at each level. Mirrors the client's
    // findItemByIndex / endBehavior.targetIndex semantics: e.g. {1, 11} means
    // top-level item 1 (the 2nd item — a group), then its child 11 (the 12th).
    // Returns an empty string if the path is empty or out of range.
    // Thread-safe wrapper around the internal resolver.
    std::string item_uuid_by_index(const std::vector<int>& path) const;

    // User-set "Up Next" override. When the currently-playing item ends with
    // endBehavior.action == "next", this uuid is consumed (and cleared)
    // before falling back to the static sibling order. Pass empty string to
    // clear without consuming. Safe to call at any time.
    //
    // `manual` records WHO armed it. An operator-set arming (the default —
    // every client/REST call means the operator picked it) is sticky: the
    // server's own auto-arming never clobbers it. An arming the server derived
    // itself (arm_next_after_stop / arm_first_item_on_open) passes false, so a
    // later auto-arm may replace it once it goes stale. Without this
    // distinction, an auto-arming left over from "open project" or from an
    // earlier stop blocked ALL subsequent auto-arming — e.g. jumping into a
    // group left "Up Next" stuck on the old item and never armed the group's
    // 2nd child when its 1st finished.
    void set_next_item_override(const std::string& uuid, bool manual = true);
    // Current "Up Next" override, or empty if none. Used by the control
    // server to seed newly-connected clients with the live override state.
    std::string next_item_override() const;

    // ---- Show-control surface (shared operator UI state) -----------------
    // The server owns the operator-facing UI state that every client AND
    // every control surface has to agree on: which playlist item is selected,
    // whether Show Mode is engaged, and the display locale. Clients push
    // changes here and re-render from the broadcast, so a Companion button and
    // the on-screen playlist can never disagree about what is selected.
    // Each setter returns true when the value actually changed (no-ops are
    // never broadcast) and fans the change out via the ui_state_broadcaster.

    // uuid of the selected playlist item, or empty when nothing is selected.
    std::string selected_item_uuid() const;
    // Select an item by uuid. Pass an empty string to clear the selection.
    bool set_selected_item(const std::string& uuid);
    // Move the selection `delta` places through the flattened playlist — the
    // same depth-first order (group node, then its children) that the client's
    // Select Up / Select Down keys walk. The ends clamp rather than wrap.
    // Returns the newly selected uuid, or empty when the playlist has no items.
    //
    // With nothing selected, `anchor_candidates` (the items currently playing)
    // supplies the notional current position and the step is taken from there,
    // so a control surface pressing Select Down mid-show lands on the cue
    // *after* the one that's playing rather than jumping back to the top of the
    // playlist. When several are playing we take the one furthest down the
    // playlist — a show advances downward, so that's the operator's position.
    // With nothing selected and nothing playing, the step starts from the top.
    //
    // In a show with playlist tabs the step keeps to one tab and stops at its
    // edge (F-05): the tab named by `scope.tab_id` (what the caller is looking
    // at), else the selected cue's, else the furthest playing cue's, else the
    // first. `scope.whole_show` walks every tab, as before tabs existed.
    using SelectionScope = StepScope;
    std::string step_selection(int delta,
                               const std::vector<std::string>& anchor_candidates = {},
                               const SelectionScope& scope = {});

    // Show Mode: the simplified, touch-friendly playback view. Server-owned so
    // a Companion button, a tablet and the operator's laptop stay in step.
    bool show_mode() const;
    void set_show_mode(bool enabled);
    bool toggle_show_mode();   // returns the resulting state

    // The installation's DEFAULT display locale (a code from the client's
    // locale set, e.g. "en", "el") — what a connection is given when it has
    // expressed no preference of its own, and what a control surface with no
    // session (Companion polling the external-control snapshot) labels itself
    // in.
    //
    // It is not "the" locale any more (U2). Language is a presentation
    // preference, so it belongs to the person, not the rig: one operator
    // switching to Greek used to switch every other client and every control
    // surface with them. Each WebSocket connection now carries its own, and
    // this is only the value it starts from — the Server tier of the override
    // chain, with the User tier above it.
    //
    // Deliberately does NOT broadcast. Who should hear about a change to the
    // default depends on which sessions have overridden it, and the sessions
    // live in the control server; fanning out from here could only be
    // all-or-nothing. See POST /api/ui/locale.
    std::string default_ui_locale() const;
    void set_default_ui_locale(const std::string& code);

    // Install a callback invoked whenever any of the above changes. Called
    // with a complete doc_patch payload, with no ProjectState lock held. The
    // control server installs this to fan the change out to every client.
    void set_ui_state_broadcaster(std::function<void(const json&)> cb);

    // The meter display units the currently-connected operators have chosen
    // for themselves (U4 moved settings.meterMode to the person). The control
    // server owns the session list, so it supplies the whole set whenever it
    // changes rather than this class trying to look at connections it cannot
    // see — the same shape as the locale fan-out above.
    //
    // The server does not draw meters, so it reads these for exactly one
    // thing: true-peak and loudness are real DSP on the audio thread, and are
    // gated on whether anybody is actually looking at them. That gate has to
    // be the UNION of what everyone wants, because the meter frame is computed
    // once and broadcast — there is no per-connection DSP to gate.
    //
    // A User-tier value therefore spends CPU on the audio thread, which R2
    // would normally forbid outright. It is admitted for one reason: the union
    // can only ever reach a state a single project setting could already reach
    // on its own, so the worst case is unchanged. Per-user BALLISTICS remain
    // Project-owned (Q5) precisely because those change the numbers everyone
    // is shown, not merely who pays for computing them.
    //
    // Duplicates are harmless; an empty set means nobody has chosen and the
    // project's implied unit stands alone.
    void set_user_meter_modes(std::vector<std::string> modes);

    // The four User-tier values the loaded document is still carrying, if any:
    // theme, playbackKeys, meterMode, uiScrollToPlaying. This is the seed for
    // a user profile that has none, and it is why save() can drop them without
    // anybody losing a keymap — read once, at the moment there is finally
    // somewhere to put them. Returns an object with only the keys present.
    json legacy_user_prefs() const;

    // ---- External-control surface (Bitfocus Companion, custom remotes) ----
    // Compact machine-readable transport summary: project header facts, every
    // on-air item (name, colour, index path, elapsed/remaining), the effective
    // "Up Next" target, selection + Show Mode, master gain/limiter state and
    // cart-slot bindings. Built for polling-free control surfaces — fetch once
    // on connect, then keep it fresh from the /ws push messages (cue_state,
    // meters, doc_patch).
    json state_summary() const;

    // GO: trigger whatever is armed as "Up Next". Uses the user-set override
    // when present (consumed on success), otherwise derives the target from
    // the currently-playing item's endBehavior — mirroring the client's GO
    // button. Returns the uuid triggered, or empty if nothing was armed /
    // derivable / loaded.
    std::string go();

    // Item uuid bound to a cart slot, or empty if the slot is unbound.
    std::string cart_slot_item_uuid(int slot) const;

    // ---- Playlist tabs and cart pages (#74), see show_tabs.hpp -------------
    // What's bound to `cart` on `page` (both zero-based), or empty.
    std::string cart_item_at(int page, int cart) const;
    // What's bound to a raw slot number (the `slot` of summary.cart), or empty
    // when no page shows that slot (F-04: the index API means the raw slot, so
    // it never changes when pages are reordered).
    std::string cart_item_at_slot(int slot) const;
    // { playlistTabs, cartPages, limits }
    json project_tabs() const;

    // ---- Credentials (F-01, F-23) -----------------------------------------
    // Every HTTP header text anywhere in `j` (a document, an item, a frame, a
    // connection list) with its secret values masked, or every value when
    // `all_values` (an API token's view). No client is ever sent a secret:
    // the control server runs every JSON it sends through this.
    static void mask_secrets(json& j, bool all_values);
    // Cheap pre-check on a serialised payload: false means nothing to mask.
    static bool may_hold_secrets(const std::string& serialized);
    // { cartSlotKeys, cartPinnedKeys }: the position keys (position on a page
    // → key) and the keys pinned to one cart (raw slot → key), checked.
    json cart_keys() const;
    // Replaces whichever of the two `patch` carries; returns what's stored.
    json set_cart_keys(const json& patch);
    // Drops pins whose cart is no longer bound (F-13). The new pin map when
    // anything went, else null.
    json drop_pins_without_carts();
    // Replaces whichever of playlistTabs / cartPages the patch carries.
    // Carts no page owns any more are removed with their pins (F-18); their
    // slots are added to `removed_slots`.
    json set_project_tabs(const json& patch, std::vector<int>* removed_slots = nullptr);
    // Every page with its carts, for control surfaces.
    json cart_pages() const;

    // ---- Per-device routing ---------------------------------------------
    // Ensure a "device mixer" exists for `device_name` (the user-visible
    // name from /api/devices). Opens the audio device if needed, creates a
    // dedicated mixer + two master channels routed to it. Returns the
    // mixer id, or empty on failure (device not found).
    audio::MixerChannelId ensure_device_routing(const std::string& device_name);

    // Route a cue's first two source channels to the given mixer, removing
    // any prior item-to-mixer routes for this cue (so the cue plays through
    // exactly one device's mixer).
    void route_cue_to_mixer(const audio::CueId& cue,
                            const audio::MixerChannelId& mixer);

    // Send each of these items' loaded cues to whatever bus they now resolve
    // to. Caller must NOT hold mutex_ (this routes through the engine).
    //
    // Routing used to be established only in play_item(), so re-assigning a
    // cue's bus did nothing until the next time it was fired — the mixer said
    // one thing and the audio did another. Pass a group's uuid to move every
    // audio descendant that inherits from it.
    void reroute_items_to_buses(const std::vector<std::string>& item_uuids);

    // ---- Preview --------------------------------------------------------
    // Play an item through the preview-role bus (the same strip PFL feeds).
    // This is independent of the main project playback — the user can
    // preview one cue while another plays through the house (DJ-style
    // pre-listen). At most one preview is
    // active at a time; starting a new one replaces the old. Returns true
    // on success.
    // `start_seconds` (source-file time) starts the audition there instead
    // of at the in-point: the Playback tab's "Preview from cursor".
    bool start_preview(const std::string& item_uuid,
                       std::optional<double> start_seconds = std::nullopt);
    // Stops the audition and — when there was one — announces it through the
    // preview-stopped broadcaster, whoever asked: the DELETE route, a moved
    // preview role, Stop All, or the audition simply reaching its end.
    bool stop_preview();
    // uuid of the currently-previewing item, or empty if no preview active.
    std::string current_preview_item_uuid() const;
    // Engine cue ID for the active preview, or an empty CueId if none.
    audio::CueId current_preview_cue_id() const;

    // Route every LTC-enabled cue's synthetic LTC source channel to whatever
    // this machine binds settings.ltcOutput to. Safe to call at any time
    // without holding mutex_ — it acquires the lock internally as needed and
    // delegates engine operations to independently-locked engine APIs.
    //
    // The name is a LOGICAL OUTPUT, resolved exactly like a bus's (D38): the
    // output map wins, an unmapped name is a device name only if that device
    // is present, and otherwise timecode is silent. The default device is
    // never substituted — see apply_ltc_output_routing() for why the house is
    // the one place LTC must not appear.
    void apply_ltc_output_routing();

    // Re-route all cues that have no per-item deviceOverride to the project's
    // configured defaultOutputDevice mixer. Called when defaultOutputDevice
    // changes in settings (including during playback).
    void apply_default_device_routing();


    // Cart slot binding (slot → item uuid). Slot < 0 clears.
    bool set_cart_slot(int slot, const std::string& item_uuid);
    // Whether some cart page shows `slot` (show_tabs.hpp slot_is_shown).
    bool cart_slot_is_shown(int slot) const;
    bool clear_cart_slot(int slot);

    // patch_theme() was removed in U4 along with PATCH /api/project/theme —
    // a theme belongs to whoever is looking at the screen, not to the show,
    // and lives in a user profile or the client's machine store now. What
    // remains of `theme` in a document is legacy: read once as a seed by
    // legacy_user_prefs(), and dropped by save().

    // Settings are validated against a registry (see the table in the .cpp):
    // a key that is unknown, wrongly typed, or outside its range is dropped
    // rather than stored, and numeric values clamp to their range. The patch
    // as a whole still succeeds — the client round-trips its entire settings
    // object on every edit, so failing the request over one stray key would
    // break every settings change in the app. Pass `dropped_out` to learn
    // which keys did not land, e.g. to report them on the API response.
    //
    // `from_event`: an event moved these settings (the liveplay plugin's
    // stop-fade-mode). Like an event's bus change, that moves the show's
    // state, not the show: the operator's value is what gets saved (F-22).
    bool patch_settings(const json& patch,
                        std::vector<std::string>* dropped_out = nullptr,
                        bool from_event = false);

    // ---- Introspection ---------------------------------------------------
    std::vector<CueMeta> list_cues() const;
    std::optional<CueMeta> find_cue(const audio::CueId& id) const;

    std::vector<MixerChannelMeta> list_mixer_channels() const;

    // Bus definitions in display order, each with the uuids of the items that
    // resolve to it (an item's own busId, else the nearest ancestor group's,
    // else Main). The membership list is what the mixer's channel-detail view
    // shows as "what feeds this bus".
    struct BusInfo {
        BusDef                   def;
        // The master pair this bus's hardware output occupies (D32): 0/1 for
        // the master role, the reserved pair for the preview role, a pool
        // pair for any other bus that resolved to hardware. Empty when it
        // holds none.
        std::optional<std::pair<audio::MasterChannelIndex,
                                audio::MasterChannelIndex>> masters;
        audio::MixerChannelId    mixer;      // empty when not materialised
        std::vector<std::string> item_uuids;
        // Live, not persisted — read from the strip. See list_buses().
        bool                     pfl = false;
        // Whether this bus actually reaches hardware (D10/D26). The UI cannot
        // work this out from the output map alone: a bus may name a device
        // directly, or the built-in Main Out, neither of which is in the map.
        bool                     bound = false;
        // Output-kind buses: the playback devices this machine resolves the
        // target to, by their real enumerated names (so "OUT 3-4 (BEHRINGER…)"
        // reports "OUT 3-4 (2- BEHRINGER…)" when Windows renumbered it).
        // Empty when it reaches nothing; "" stands for the default device.
        std::vector<std::string> output_devices;
        // Preview bus only, and live rather than persisted: the mono-sum
        // audition (see set_monitor_mono). False on every other bus.
        bool                     mono_check = false;
    };
    std::vector<BusInfo> list_buses() const;
    // Engine strip for a bus id (takes the lock), or empty. Cheap: for a
    // caller that polls it, like the analyser re-resolving its target.
    audio::MixerChannelId bus_strip(const std::string& bus_id) const {
        std::lock_guard lock{mutex_};
        return mixer_for_bus(bus_id);
    }

    // ---- Bus mutation ----------------------------------------------------
    // All three write document_["buses"] so the change survives a save, and
    // touch only the affected strip so other buses keep playing.
    // Every refusal is its own value rather than a bare "no", because each
    // one is a different thing to go and fix, and reporting a deliberate rule
    // as "no such bus" would send whoever hit it looking for the wrong
    // problem. The control server turns these into 409 texts.
    enum class PatchBusResult {
        Ok,
        NotFound,
        // The preview bus pointed at another bus. PFL in the house — the
        // accident §2.4 exists to prevent. The preview bus goes to hardware
        // or nowhere.
        RefusedPreviewToBus,
        // The master bus pointed at another bus. The house is an output.
        RefusedMasterToBus,
        // output.target names no bus at all.
        UnknownTarget,
        // output.target names the preview bus, which nothing may feed (D25).
        IllegalTarget,
        // The edge would close a loop. Refused here so the render thread can
        // never be handed one — see D6.
        Cycle,
        // {master:false} / {preview:false}: a role is moved, never dropped.
        RoleCannotBeDropped,
        // A role was offered to a bus that does not send to an output. Both
        // roles require Output-kind (D25); the caller re-routes first.
        RoleNeedsOutput,
        // A role was offered to the bus holding the other role. Never the
        // same bus (D24).
        RoleConflict,
        // The preview role was offered to a bus other buses feed. Nothing may
        // target the preview bus (D25); the caller re-routes the feeders
        // first rather than having them silently re-pointed.
        RoleTargetFed,
        // ---- Aux sends (M1) ----
        // Their own values rather than reusing the four above, because the
        // operator is told what was refused and "the Preview bus cannot be
        // routed to another bus" is not true of the thing they just tried.
        // The rules differ too: the master bus may send but may not be routed.
        //
        // The preview bus tried to send. Its content is every PFL'd channel,
        // and a send is still a path into the house (§2.4).
        RefusedPreviewSend,
        // The send names no bus at all.
        SendUnknownTarget,
        // The send names the preview bus, which nothing may feed (D25).
        SendIllegalTarget,
        // The send would close a loop, counting BOTH edge kinds — a cycle can
        // run through a send and out of an output.
        SendCycle,
    };
    // `why`, when given, receives Ok on success or the refusal that stopped
    // it, so the REST layer can answer 409 rather than "no strip available".
    std::optional<BusDef> create_bus(const json& spec,
                                     PatchBusResult* why = nullptr);
    // `materialised_output`, when given, receives the name of a logical output
    // this patch created in the output map, or stays empty. Setting a bus's
    // output to a device present on this machine adds an entry of that name to
    // outputs.json rather than leaning on OutputMap's identity fallback, so the
    // document names a logical output the map actually carries — see the
    // comment at the call site. The REST layer uses it to broadcast
    // `outputs_changed`, since a second client's output-map view is now stale.
    PatchBusResult patch_bus(const std::string& id, const json& patch,
                             std::string* materialised_output = nullptr);
    // The same change made by an EVENT (a fade landing, a mute cue). The mixer
    // and every client follow it, but it is show state, not the show: save()
    // keeps writing the value the operator had there, until the operator sets
    // that field again (patch_bus). A desk's scene recall works the same way.
    PatchBusResult patch_bus_from_event(const std::string& id, const json& patch);
    // Refuses a role holder (D24) — `why`, when given, receives the reason
    // in the words the API reports. Items assigned to the deleted bus fall
    // back to the master bus by having their busId cleared; buses that fed
    // it are retargeted to the master bus (D9).
    bool delete_bus(const std::string& id, std::string* why = nullptr);

    // Live pan, for the duration of a drag: moves the send gains without
    // writing the document or broadcasting, the way the strip-level gain and
    // mute endpoints do. The client persists the final value with patch_bus
    // when the gesture settles.
    bool set_bus_pan_live(const std::string& id, float pan);

    // Live tone controls, for the duration of a knob drag: pushes coefficients
    // straight at the strip without writing the document or broadcasting, the
    // same shape as set_bus_pan_live. The client PATCHes the settled value.
    bool set_bus_dsp_live(const std::string& id, const json& dsp);

    // One send's level, live, the same shape again: for the steps of an
    // event's send fade, which patch_bus settles when it lands. False if the
    // bus has no such send or its destination has no strip.
    bool set_bus_send_live(const std::string& id, const std::string& send_id, float level_db);

    // Turn a bus's stored tone controls into engine parameters. Public because
    // the shape of StripDspParams is the engine's, not the document's, and
    // both the materialise path and the live path need the same translation.
    //
    // Not static: the preview bus's parameters depend on the live mono-check
    // flag as well as on what the document says.
    audio::StripDspParams dsp_params_for(const BusDef& bus) const;

    // ---- Mono-sum audition -----------------------------------------------
    // Fold the preview bus to mono, so what is in the phones can be checked
    // for mono compatibility without touching the house. PFL a bus, press
    // this, and anything that cancels when summed will audibly drop out.
    //
    // Implemented as the preview strip's own width control forced to 0, which
    // is exactly a mono fold, so it costs no new DSP and glides over ~20 ms
    // instead of clicking.
    //
    // Deliberately amplitude-preserving rather than kDefaultDownmixDb: at
    // width 0 both lanes become (L+R)/2, so mono-compatible material — the
    // common case, and the case you are checking against — does not change
    // level at all. A power-preserving fold would make the check 3 dB louder
    // on exactly that material, and a louder A/B always sounds better. The
    // -3 dB constant still governs actually ROUTING a stereo bus to a mono
    // output (§2.5.2); this is an audition, which is a different question.
    //
    // Not persisted, for the same reason PFL is not: it is what the operator
    // is listening to right now, not part of the show.
    bool set_monitor_mono(bool on);
    bool monitor_mono() const noexcept {
        return monitor_mono_.load(std::memory_order_relaxed);
    }

    // ---- PFL -------------------------------------------------------------
    // Raise or lower pre-fade listen on a bus: a pre-fader, pre-mute tap into
    // the preview bus. Nothing else changes — the house mix is untouched and
    // several buses can be PFL'd at once, which is the point of PFL over solo.
    //
    // Not written to the document. PFL is what the operator is listening to
    // right now, not part of the show, so it does not survive a reload.
    // Refused for the preview bus itself, which is the destination.
    bool set_bus_pfl(const std::string& id, bool on);
    // Drop PFL everywhere. Returns how many buses were cleared.
    std::size_t clear_all_pfl();

    // Re-wire the buses an output-map edit actually moved, and only those.
    // Call after OutputMap changes: a bus already pointing at "FOH" keeps the
    // routing it was wired with otherwise, so remapping FOH would appear to do
    // nothing until the project was reloaded.
    //
    // Deliberately narrow. Rewiring every bus would drop audio on buses the
    // edit did not touch, which is not acceptable mid-show, so each bus is
    // re-resolved and left alone unless its channels differ from what it was
    // wired to. Returns the number of buses moved.
    std::size_t rewire_buses_for_output_map();

    // Re-read the machine's playback device list (D26). `bound` for an
    // Output-kind bus that names a device directly is decided against this
    // cache, never against a live enumeration — list_buses() runs under the
    // lock and on every mixer poll, and enumerating opens a backend context.
    // Called where the list can have changed: at materialise / wire time and
    // from GET /api/devices. Never from the render thread.
    void refresh_device_cache();

    std::filesystem::path media_root() const;
    void set_media_root(std::filesystem::path p);

    audio::AudioEngine& engine() noexcept { return engine_; }

    // Snapshot of current playback state for crash-resume purposes.
    struct PlaybackSnapshot {
        std::string project_file;   // empty if no project is open
        std::string item_uuid;      // empty if nothing is playing
        double      position_sec = 0.0;
    };
    // Thread-safe; safe to call from the heartbeat loop every 200 ms.
    PlaybackSnapshot current_playback_snapshot() const;

    // Audio-load progress accessors — the document JSON arrives instantly,
    // but the engine load can take seconds for big projects. The client
    // shows a progress bar based on these.
    bool         audio_loading() const noexcept { return loading_audio_.load(); }
    std::size_t  audio_loaded_count() const noexcept { return load_progress_loaded_.load(); }
    std::size_t  audio_total_count()  const noexcept { return load_progress_total_.load(); }

private:
    audio::AudioEngine&        engine_;
    // Logical output name → hardware, owned by the server (see output_map.hpp).
    OutputMap&                 outputs_;
    mutable std::mutex         mutex_;
    std::mutex                 mirror_mutex_;

    std::unordered_map<std::string, CueMeta>          cues_;
    std::unordered_map<std::string, MixerChannelMeta> mixers_;
    std::vector<RouteSendV2>       item_routes_;
    std::vector<MixerToMasterV2>   mixer_routes_;
    std::vector<MasterAssignment>  master_assignments_;

    std::filesystem::path media_root_ = std::filesystem::current_path() / "media";
    std::string           project_name_ = "Untitled";
    std::filesystem::path project_file_path_;

    // missing_media()'s background file check. Shared with the scan's detached
    // thread rather than reached through `this`, because a stat on a dead mount
    // may never return and the thread can outlive us.
    struct MediaScan {
        std::mutex              m;
        std::condition_variable cv;
        bool                    running  = false;
        // A poll gave up waiting for the running scan; the rest don't wait.
        bool                    waited_out = false;
        std::uint64_t           finished = 0;     // scans completed
        // The last finished scan: media reference -> its file is missing.
        std::unordered_map<std::string, bool> missing_by_ref;
    };
    std::shared_ptr<MediaScan> media_scan_ = std::make_shared<MediaScan>();

    // Bus fields an event has changed since the operator last set them: bus
    // id -> JSON pointer into that bus's document entry ("/gainDb",
    // "/dsp/hpf/freq") -> the operator's value (nullopt: there was none).
    // save() writes these instead of the live value. Under mutex_.
    std::unordered_map<std::string, std::map<std::string, std::optional<json>>> event_bus_overrides_;
    // The same for settings an event changed (F-22): key → the operator's
    // value (nullopt = absent), written back by save(). Under mutex_.
    std::map<std::string, std::optional<json>> event_settings_overrides_;
    // Until when a further Stop All counts as the double tap (a panic): the
    // last one's fade plus kStopAllDoubleTap. Under mutex_.
    std::chrono::steady_clock::time_point stop_all_tap_until_{};
    static constexpr std::chrono::milliseconds kStopAllDoubleTap{500};
    // patch_bus's work, whoever asked (patch_bus / patch_bus_from_event).
    PatchBusResult apply_bus_patch(const std::string& id, const json& patch,
                                   std::string* materialised_output);

    // The full client-side project document (items, cart, theme, etc.). The
    // server treats most of this as opaque user data — only audio items have
    // engine-facing meaning, and they are mirrored into `cues_`. We keep the
    // whole document here so a remote client can fetch it back via GET.
    json document_;

    // Repair info from the last load. Consumed by consume_repair_info().
    RepairInfo pending_repair_info_;

    // What the last load_buses_locked() had to migrate. Consumed by
    // consume_bus_migration_summary(). Guarded by mutex_.
    BusMigrationSummary pending_bus_migration_;

    // uuid → engine cue id, for audio items currently loaded.
    std::unordered_map<std::string, audio::CueId> item_uuid_to_cue_;

    // Pending "Up Next" override set by the user mid-playback. Consumed and
    // cleared when the currently-playing item's end-behavior fires "next".
    // Guarded by mutex_.
    std::string next_item_override_;
    // True when next_item_override_ was set by the operator rather than derived
    // by the server. See set_next_item_override(). Guarded by mutex_.
    bool next_item_override_manual_{false};

    // Shared operator UI state (see the Show-control surface above). All
    // guarded by mutex_.
    std::string selected_item_uuid_;
    bool        show_mode_ = false;
    // The installation default, not the locale. See default_ui_locale().
    std::string default_ui_locale_ = "en";

    // Trigger ordering: every play_item() stamps the item with the next value
    // of trigger_seq_counter_, so control surfaces can tell which of several
    // on-air items was fired LAST (what an operator means by "currently
    // playing") rather than which sits highest in the playlist. Guarded by
    // mutex_; entries are dropped when the project resets.
    std::unordered_map<std::string, long long> item_trigger_seq_;
    long long                                  trigger_seq_counter_ = 0;

    // Background "audio mirror is still in progress" state. Exposed to
    // clients via /api/project so the UI can show a progress bar without
    // blocking on the mirror finishing.
    std::atomic<bool>        loading_audio_{false};
    std::atomic<std::size_t> load_progress_loaded_{0};
    std::atomic<std::size_t> load_progress_total_{0};
    std::thread              load_thread_;

    // Per-device routing infrastructure: each unique output device name
    // referenced by any item's deviceOverride gets its own mixer + a pair
    // of master channels wired to that device. Indexed by device display
    // name. The default device's entry is the "Main" mixer + masters 0/1
    // that the engine sets up automatically.
    struct DeviceRouting {
        audio::DeviceId            device;
        audio::MixerChannelId      mixer;
        audio::MasterChannelIndex  master_l;
        audio::MasterChannelIndex  master_r;
    };
    std::unordered_map<std::string, DeviceRouting> device_routings_;

    // Where timecode goes. Its own record rather than an entry in
    // device_routings_, because that map is keyed by DEVICE name while
    // settings.ltcOutput is a LOGICAL one: the two namespaces can collide on
    // the same string and mean different hardware channels (an override named
    // "MOTU 8A" is that card's 0/1; an output map entry of the same name can
    // be its 6/7), and sharing one row would silently hand LTC the other's
    // wiring. `wired` is what the name resolved to when the routing was built,
    // so a re-resolve that lands in the same place leaves a running feed
    // alone — the same no-churn rule rewire_buses_for_output_map() applies.
    struct LtcRouting {
        std::string                    output_name;   // the logical name
        std::vector<OutputMap::Channel> wired;        // what it resolved to
        audio::DeviceId                device;
        audio::MixerChannelId          mixer;
        audio::MasterChannelIndex      master_l = 0;
        audio::MasterChannelIndex      master_r = 0;
        bool                           active = false;
    };
    LtcRouting ltc_routing_;

    // Tear the LTC feed down and hand its master pair back. Caller holds
    // mutex_ — engine calls are independently locked.
    void release_ltc_routing_locked();

    // Make ltc_routing_ describe where `output_name` goes on this machine and
    // return the strip timecode should be sent to, or an empty id when the
    // name resolves to nothing (which is the answer for an unmapped output
    // naming hardware this venue does not have). Re-resolving to the same
    // channels leaves the running feed untouched. Caller must NOT hold mutex_.
    audio::MixerChannelId ensure_ltc_routing(const std::string& output_name);

    // ---- Buses -----------------------------------------------------------
    // Definitions as loaded from the document, in display order, and the
    // engine mixer strip each one was materialised onto. Both guarded by
    // mutex_ and rebuilt whenever the document is loaded or replaced.
    std::vector<BusDef> buses_;

    // What a bus was materialised onto. A bus keeps its master pair for its
    // lifetime, so changing where it outputs re-points those masters rather
    // than reserving a fresh pair each time.
    struct BusRouting {
        audio::MixerChannelId     mixer;
        audio::MasterChannelIndex master_l    = 0;
        audio::MasterChannelIndex master_r    = 0;
        bool                      has_masters = false;
        // The master-role bus sits on masters 0/1 — the house pair, which the
        // engine's own default routing also targets — not on a pair drawn
        // from the pool (D27). Flagged so unwiring takes the sends and the
        // device assignment off 0/1 without handing that pair to the pool.
        bool                      house_pair  = false;
        // What the bus's logical output name resolved to when it was wired.
        // Kept so an output-map edit can rewire only the buses the edit
        // actually moved, instead of interrupting every bus on the desk.
        // Empty for Bus-kind buses, which do not consult the map.
        std::vector<OutputMap::Channel> wired_channels;
        // The bus id this strip's mixer→mixer send was wired to, empty unless
        // the bus is Bus-kind and the send actually went in. Recorded for the
        // same reason wired_channels is: unwire_bus has to know which kind of
        // edge it is taking down, and a bus that changed kind must drop the
        // send it used to hold rather than leave it feeding the old strip.
        std::string wired_bus_target;
        // Destination bus ids of the aux sends (M1) currently in the engine
        // for this strip. Kept so wire_bus_sends can RECONCILE rather than
        // rebuild: a send that is still wanted is re-issued in place, and only
        // one that has gone is torn down. Clearing them all and re-adding
        // would drop a block of audio out of every foldback on every pan drag.
        std::vector<std::string> wired_sends;
        // The preview bus sits on the master pair the engine reserves at the
        // top of the bus, not on one drawn from the pool. Flagged so unwiring
        // releases the routing without handing that pair out to a bus that
        // would then be sharing the operator's headphones.
        bool                      reserved_pair = false;
    };
    std::unordered_map<std::string, BusRouting> bus_routings_;

    // Bus ids already reported as unknown, so an item pointing at a bus that
    // no longer exists is logged once rather than on every save and every
    // mixer poll. Cleared by load_buses_locked(). Guarded by mutex_.
    mutable std::unordered_set<std::string> warned_unknown_buses_;

    // Master pairs handed back by deleted or rewired buses. Reused before the
    // monotonic counter grows — without this, repeatedly changing a bus's
    // output would walk the counter into the preview reserve and exhaust it.
    std::vector<audio::MasterChannelIndex> free_master_pairs_;

    // The mono-sum audition. Atomic rather than mutex-guarded because
    // dsp_params_for reads it while building parameters and takes no lock.
    // Never written to the document — see set_monitor_mono.
    std::atomic<bool> monitor_mono_{false};

    // Playback device names as of the last refresh_device_cache(). Guarded by
    // mutex_. See refresh_device_cache().
    std::vector<std::string> known_devices_;

    // Cue ids whose decoder has already been primed, so priming happens once
    // per cue rather than once per mirror. The mirror runs on every save, and
    // priming is a seek plus a two-second decode per cart binding — a real
    // load spike mid-show, for cues that were already hot. Guarded by mutex_;
    // entries are dropped by forget_primed_cue_locked() when a cue is
    // unloaded, so a replaced file is primed again.
    std::unordered_set<std::string> primed_cues_;
    void forget_primed_cue_locked(const audio::CueId& id) {
        primed_cues_.erase(id.value);
    }

    // The settings-derived engine parameters last applied, so the mirror
    // (which runs on every save) re-applies only what actually changed.
    // Re-applying an unchanged limiter ceiling is not a no-op: it rebuilds
    // the master limiters and zeroes their lookahead delay lines — five
    // milliseconds of silence on the house output per save (the save-time
    // pop). Written by the mirror thread and by patch_settings(); guarded by
    // applied_engine_settings_mutex_ (NOT mutex_ — the mirror applies these
    // outside the project lock). Empty until the first mirror, which
    // therefore applies everything once.
    struct AppliedEngineSettings {
        float                  ceiling_db      = -0.3f;
        bool                   limiter_enabled = true;
        audio::MeterBallistics ballistics{};
        bool                   true_peak       = false;
        bool                   loudness        = false;
    };
    std::optional<AppliedEngineSettings> applied_engine_settings_;
    std::mutex                           applied_engine_settings_mutex_;

    // Meter display units chosen by the operators currently connected — see
    // set_user_meter_modes(). Guarded by its own mutex because the control
    // server writes it from the socket threads, while the gate that reads it
    // runs on the mirror thread and on settings patches.
    std::vector<std::string> user_meter_modes_;
    mutable std::mutex       user_meter_modes_mutex_;

    // {true_peak, loudness}: does the DSP need to run, given this project's
    // implied unit and everything the connected operators asked for.
    std::pair<bool, bool> meter_gate_for(const json& settings) const;
    // Compute the above from the live document and push any change into the
    // engine. The ONE place outside the mirror that touches the gate.
    void                  apply_meter_gate();

    // Read document_["buses"] into buses_, settling the master/preview roles
    // (D24/D34/D35), migrating legacy outputs (D25), settings.previewDevice
    // (D28) and per-item deviceOverride values into real buses. Caller
    // holds mutex_.
    void load_buses_locked();
    // The U4 legacy read: what the document still carries, and how much of it
    // is worth telling the operator about. Caller holds mutex_.
    json legacy_user_prefs_locked() const;
    int  count_legacy_user_prefs_locked() const;
    // One-way conversion of the pre-bus per-item `deviceOverride` field into
    // buses. Caller holds mutex_; runs as part of load_buses_locked().
    void migrate_device_overrides_locked(BusMigrationSummary& summary);
    // Create an engine mixer strip per bus and wire its output. Caller must
    // NOT hold mutex_ (engine calls take their own locks).
    void materialise_buses();
    // Serialise buses_ back into document_["buses"]. Caller holds mutex_.
    void write_buses_to_document_locked();
    // Resolve an item's effective bus by walking up its group ancestry.
    // Returns the master bus when nothing along the chain assigns one.
    std::string resolve_item_bus(const std::string& item_uuid) const;
    // The bus carrying a role, or null when none does — which load_buses_
    // locked() makes impossible for a loaded document. Caller holds mutex_.
    const BusDef* master_bus_locked() const;
    const BusDef* preview_bus_locked() const;
    std::string   master_bus_id_locked() const;
    std::string   preview_bus_id_locked() const;
    // The present playback device `name` refers to, by its real enumerated
    // name, per the last refresh_device_cache(): an exact match, else the one
    // device whose normalised name matches (audio/device_name.hpp — Windows'
    // "2- " renumbering, case). Empty when absent or ambiguous. Caller holds
    // mutex_.
    std::string present_device_locked(const std::string& name) const;
    bool device_present_locked(const std::string& name) const {
        return !present_device_locked(name).empty();
    }
    // Hand a role to `new_id` (which must already carry the flag in buses_),
    // taking it off `old_id`: both strips are unwired and re-wired, the
    // engine's master/monitor designation follows, and an active preview is
    // stopped when the preview role moves. Caller must NOT hold mutex_.
    void rewire_role_move(bool master_role, const std::string& old_id,
                          const std::string& new_id);
    // Engine strip for a bus id, or empty if unknown / not materialised.
    audio::MixerChannelId mixer_for_bus(const std::string& bus_id) const;
    // Reserve the next free pair of master channels below the preview reserve.
    // False when the bus is exhausted. Caller holds mutex_.
    bool allocate_master_pair_locked(audio::MasterChannelIndex& l,
                                     audio::MasterChannelIndex& r);
    // Return a pair to the pool for reuse. Caller holds mutex_.
    void release_master_pair_locked(audio::MasterChannelIndex l);
    // Connect a materialised strip to wherever its bus says it goes, reserving
    // a master pair if the destination needs one. Caller must NOT hold mutex_.
    //
    // `strips`, when given, is where a Bus-kind destination is looked up
    // instead of bus_routings_. materialise_buses() needs it: it builds every
    // strip before wiring any edge, and until it swaps its table in,
    // bus_routings_ still names the outgoing project's strips — which have
    // already been removed from the engine.
    void wire_bus(const BusDef& bus, BusRouting& routing,
                  const std::unordered_map<std::string, BusRouting>* strips = nullptr);
    // Reconcile the engine's aux sends for this strip against what the bus
    // definition now lists. Separate from the output wiring above because a
    // send is independent of it: a bus feeding the house can still send to a
    // foldback. Caller must NOT hold mutex_ — same contract as wire_bus.
    void wire_bus_sends(const BusDef& bus, BusRouting& routing,
                        const std::unordered_map<std::string, BusRouting>* strips = nullptr);
    // The lane mapping for a bus→bus send, by the mixer→master laws (D8):
    // width-aware pan/balance, kDefaultDownmixDb for a 2→1 fold.
    static std::vector<audio::AudioEngine::MixerLaneGain>
        bus_to_bus_lane_gains(const BusDef& src, int dst_width);
    // Whether a proposed output for `source_id` is allowed (D6). Ok, or the
    // refusal to report. `source_id` may be empty for a bus that does not
    // exist yet, which is how create_bus asks. Caller holds mutex_.
    PatchBusResult validate_bus_output_locked(const std::string& source_id,
                                              BusOutputKind kind,
                                              const std::string& target) const;
    // Whether a proposed SEND from `source_id` to `target` is allowed (M1).
    // Separate from the output validator rather than a flag on it, because the
    // rules genuinely differ: the master bus may send but may not be routed.
    // Caller holds mutex_.
    PatchBusResult validate_bus_send_locked(const std::string& source_id,
                                            const std::string& target) const;
    // Can `from` reach `to` by any signal edge — an output or a send? Both
    // kinds are summed into the destination before it renders, so both can
    // close a loop, and a cycle check that walked only one kind would miss the
    // ones that run through the other. Caller holds mutex_.
    bool bus_reaches_locked(const std::string& from, const std::string& to) const;
    // Drop sends a loaded document carried that cannot stand, counting them
    // into the migration summary so the operator is told. Runs once the bus
    // list is whole — none of its questions can be asked earlier. Caller
    // holds mutex_.
    void sanitise_bus_sends_locked(BusMigrationSummary& summary);
    // Does this bus reach hardware (D10/D26)? Output-kind is bound when its
    // target is mapped, is the built-in Main Out, or names a device that is
    // present — the preview bus only when it actually resolved to channels;
    // Bus-kind walks its chain to the
    // terminal. The walk is hop-capped, so even a document hand-edited into a
    // cycle answers rather than hangs. Caller holds mutex_.
    bool bus_reaches_hardware_locked(const std::string& bus_id) const;
    // The preview bus's own wiring: the reserved master pair, bound to
    // whatever this machine calls the headphone output. Split out because it
    // is the one bus whose master channels are fixed rather than allocated —
    // the master bus's house pair is the other, and wire_bus handles that
    // inline because it is the ordinary Output path aimed at 0/1.
    void wire_preview_bus(const BusDef& bus, BusRouting& routing);
    // What a logical output name means on this machine, for wiring.
    //
    // A real mapping always wins. Unmapped, any other name is taken as a device
    // name ONLY if such a device is actually present — never OutputMap's
    // identity fallback, which hands an unmatched name to
    // open_device_by_name(), which falls back to the DEFAULT device. That
    // fallback is why a project whose sub-mix named a sound card this venue
    // does not have used to arrive in the house instead of going quiet.
    // Silence is the safe answer, and `bound` then reports false so the
    // surface can say so and the operator can decide.
    //
    // `allow_default_device` adds one branch for ordinary and master buses:
    // the built-in Main Out unmapped IS the platform default device, which is
    // what makes a fresh install produce sound with no configuration at all.
    // The preview bus passes false, because even Main Out must not reach the
    // house from there — PFL in the house is the accident PFL was chosen over
    // solo to make impossible.
    std::vector<OutputMap::Channel> resolve_output_channels(
            const std::string& logical_name, bool allow_default_device) const;
    // The same, with mutex_ already held.
    std::vector<OutputMap::Channel> resolve_output_channels_locked(
            const std::string& logical_name, bool allow_default_device) const;
    // Re-issues just the two mixer->master sends that carry a mono bus's pan.
    // Separate from wire_bus because panning must not tear the routing down:
    // route_mixer_to_master replaces an existing send in place, so a pan drag
    // never drops audio or churns the device assignment.
    // `strips` has the same meaning as it does for wire_bus: where a Bus-kind
    // destination is looked up when bus_routings_ is not yet the live table.
    void apply_bus_pan(const BusDef& bus, const BusRouting& routing,
                       const std::unordered_map<std::string, BusRouting>* strips = nullptr);
    // The strip a bus id was materialised onto, and that bus's width, without
    // the caller holding mutex_. Empty when the bus is unknown or has no
    // strip. `strips` overrides bus_routings_ — see wire_bus.
    audio::MixerChannelId resolve_bus_strip(
            const std::string& bus_id,
            const std::unordered_map<std::string, BusRouting>* strips,
            int* width_out,
            bool* preview_out = nullptr) const;
    // Re-issue the send gains of every bus whose output feeds `target_id`.
    // The lane law of a bus->bus send depends on BOTH widths (D8), so a bus
    // that changes width has to move the sends arriving at it as well as its
    // own. Replaces the sends in place, so no feeder ever goes silent, and
    // writes no document: nothing the feeders persist has changed. Caller must
    // NOT hold mutex_.
    void rewire_bus_feeders(const std::string& target_id);
    // Drop every master route and assignment the bus holds and return its
    // pair to the pool. Caller must NOT hold mutex_.
    void unwire_bus(BusRouting& routing);
    // Next free master channel pair when allocating new device routings.
    // Default device occupies 0/1; preview occupies the top pair of the bus
    // (see audio::preview_master_base); overrides start here and step by 2.
    static constexpr audio::MasterChannelIndex kFirstOverrideMaster = 2;
    audio::MasterChannelIndex next_override_master_ = kFirstOverrideMaster;

    // Unwire and forget every per-device override routing. Caller holds mutex_.
    void release_device_routings_locked();

    // Preview state. There is no longer a preview mixer or a separately-opened
    // preview device: pre-listen routes into the preview bus, which owns the
    // reserved master pair and is wired when the project is materialised. What
    // is left is just which cue is being auditioned.
    audio::CueId           preview_cue_;
    std::string            preview_item_uuid_;
    // Auditions Stop All has released but that are still fading out; the
    // sequencer thread unloads each once it reaches Stopped. Under mutex_.
    std::vector<audio::CueId> retired_preview_cues_;
    // Clears the preview only if `expected` is still the live one, so an
    // end-of-audition noticed on the sequencer thread cannot stop a preview
    // started a moment later. Empty `expected` = whatever is live.
    // `fade`, when given, fades the audition out instead of cutting it, and
    // leaves the cue to the sequencer to unload.
    bool stop_preview_if(const audio::CueId& expected,
                         std::optional<std::chrono::milliseconds> fade = std::nullopt);
    // Sequencer tick: notices an audition that played to its end, and unloads
    // retired ones that have gone silent.
    void poll_preview();

    // ---- Sequencer: server-side auto-advance, crossfade, ducking restore ----
    // The level of every cue a `duck-others` cue is holding down. Has its own
    // lock, and never takes ours, so it may be called under either of them.
    DuckLedger ducks_{
        [this](const audio::CueId& cue) -> std::optional<float> {
            const auto pi = engine_.find_cue_shared(cue);
            return pi ? std::optional<float>{pi->gain_db()} : std::nullopt;
        },
        [this](const audio::CueId& cue, float db, std::chrono::milliseconds ramp) {
            if (const auto pi = engine_.find_cue_shared(cue)) pi->set_gain_db(db, ramp);
        }};
    struct SequencedItem {
        std::string              uuid;
        audio::CueId             cue_id;
        double                   crossfade_sec       = 0.0;
        double                   stop_fade_sec       = 0.0;
        double                   effective_end       = 0.0;
        bool                     crossfade_triggered = false;
        bool                     stop_fade_triggered = false;
        // "Start Next" segue marker: when the playhead crosses
        // start_next_time (absolute seconds within the file, same convention
        // as ScheduledCustomAction::time_point), the next item starts at its
        // own volume/fades while this cue keeps playing. 0 = disabled.
        // start_next_fade_sec > 0 additionally begins this cue's fade-out at
        // the marker. Once triggered, the item's own end-behaviour advance is
        // suppressed (the playlist already moved on).
        double                   start_next_time      = 0.0;
        double                   start_next_fade_sec  = 0.0;
        bool                     start_next_triggered = false;
        // End-behaviour snapshot, used by the seamless-advance pre-roll so the
        // next cue can be started a hair before this one's out-point (no
        // audible gap) for auto-advancing behaviours with no crossfade / stop-
        // fade / start-next marker. Populated at play_item() time.
        std::string              end_action;            // next / goto-item / goto-index / loop / nothing
        std::string              goto_target_uuid;      // goto-item target
        std::vector<int>         goto_target_index;     // goto-index path
        bool                     advance_triggered    = false;
        // "Wait before next" (#8): seconds between this cue ending and its
        // end behaviour firing, for next / goto-* only. 0 = straight away.
        // Never armed alongside a crossfade or Start Next, which overlap the
        // next cue on purpose. Disables the seamless pre-roll for this item.
        double                   advance_delay_sec    = 0.0;
        // This play's holds on the cues it ducked, if it did. 0 = none, or
        // already handed to a pending action to release.
        DuckLedger::Token        duck_token = 0;
        // Event system (#84). The item's events, snapshotted at play_item and
        // refreshed by update_item. "time" events use absolute file seconds
        // (like start_next_time) and are scheduled a little ahead by the
        // sequencer so they land on their mark rather than on its next tick.
        std::string                    display_name;
        std::vector<events::ItemEvent> events;
        // What the sequencer saw last tick: transport changes fire pause /
        // resume / end, and a playhead that jumps back (loop, seek) re-arms
        // the "time" events behind it. last_pos < 0 = not seen yet.
        audio::TransportState          last_transport = audio::TransportState::Stopped;
        double                         last_pos       = -1.0;
        bool                           end_fired      = false;
        // Stop All took it: no more markers while it fades, and its end events
        // may not start a cue (a panic is a panic — see stop_all_cues).
        bool                           stopped_by_stop_all = false;
        // The cues whose events started this one, for its time markers.
        std::vector<std::string>       marker_chain;
        // The playlist tab whose cart started the run this cue belongs to
        // (#61): the tab's first cue, and every cue the run advanced into,
        // into the next tab too when a `continue` tab ran off its end. A stop
        // of that cart stops the whole run (F-17). Empty otherwise.
        std::string                    run_tab;
    };
    std::vector<SequencedItem> sequenced_items_;
    std::mutex                 sequencer_mutex_;
    std::thread                sequencer_thread_;
    std::atomic<bool>          sequencer_running_{false};
    // Bumped when the show's running items are dropped, so a sequencer pass
    // that collected work from the old show doesn't act on it in the new one.
    std::atomic<std::uint64_t> sequencer_epoch_{0};
    void forget_sequenced_items();

    void start_sequencer();
    void stop_sequencer();
    void sequencer_loop();
    void handle_item_ended(const SequencedItem& item);
    // The end-behaviour half of handle_item_ended: fire next / goto / loop /
    // arm Up Next. Runs straight away, or when a delayed advance falls due.
    void run_end_behaviour(const SequencedItem& item);

    // Advances waiting out their item's advance_delay_sec. Under
    // sequencer_mutex_. Stop All and a project reset cancel them all.
    struct DelayedAdvance {
        SequencedItem                         item;
        std::chrono::steady_clock::time_point due;
    };
    std::vector<DelayedAdvance> delayed_advances_;
    // Sequencer tick: fire whatever has fallen due. No lock held on entry.
    void fire_due_advances();
    // Drop every waiting advance, and tell the clients their countdown is off.
    void cancel_delayed_advances();
    // doc_patch op advance_pending: {fromUuid, dueInMs} while a wait runs,
    // fromUuid "" when none does.
    void broadcast_advance_pending(const std::string& from_uuid, long long due_in_ms);
    // One event to hand to the dispatcher. delay_sec > 0 schedules it ahead.
    struct EventFire {
        std::string       item_uuid;
        std::string       item_name;
        events::ItemEvent event;
        std::string       trigger;
        double            delay_sec = 0.0;
        bool              after_stop_all = false;   // see SequencedItem
        std::vector<std::string> marker_chain;      // see SequencedItem
    };
    // `si`'s events for a non-time trigger (start / end / pause / resume).
    static void collect_event_fires(const SequencedItem& si, const std::string& trigger,
                                    std::vector<EventFire>& out);
    // Resolve connections and queue. Takes mutex_; call with no lock held.
    void dispatch_event_fires(std::vector<EventFire> fires);
    // Builds a dispatcher job; nullopt (with `why`) if it can't run.
    std::optional<events::Job> make_event_job_locked(const events::ItemEvent& ev,
                                                     const json* draft_connection,
                                                     events::FireContext ctx,
                                                     std::string& why) const;
    // What plugins may ask of us (events::Host). Declared before events_ so
    // it outlives the dispatcher's threads.
    std::unique_ptr<events::Host>       event_host_;
    std::unique_ptr<events::Dispatcher> events_;
    // Each plugin's live level kinds (schema "levels"): plugin → kind → what
    // its schema says. Read once, after the plugins are registered: schemas are
    // rebuilt per call and the Remote watcher asks several times a second.
    struct LevelKind {
        bool        feedback = false;
        std::string max_from;   // the connection field that caps it, or ""
    };
    std::map<std::string, std::map<std::string, LevelKind>> level_kinds_;
    // The Remote pane's faders. Declared after events_, so it is destroyed
    // first: its threads call into the plugins. stop_background_work stops it
    // before the dispatcher, for the same reason.
    std::unique_ptr<RemoteLevels> remote_levels_;
    // A level control resolved against the show, or nullopt and why. Under mutex_.
    std::optional<RemoteLevels::Ref> remote_level_ref_locked(const json& control, std::string& why) const;

    // Resolve the uuid the given item should auto-advance to, for its
    // endBehavior (next / goto-item / goto-index only; empty for loop /
    // nothing / no target). For "next" this consumes the user-set "Up Next"
    // override exactly once, mirroring handle_item_ended. Takes its own locks —
    // call with no lock held. Used by the sequencer's seamless-advance pre-roll.
    std::string resolve_advance_target(const SequencedItem& item);

    // Server-authoritative "Up Next" arming for cues with no end behaviour
    // (endBehavior.action == "nothing") when settings.autoCueNextWithoutEnd-
    // Behavior is enabled. Advances the arming to the next document item; at
    // the end of the list a natural end wraps to the first item while a manual
    // stop leaves the arming untouched. Broadcasts via next_item_set doc_patch.
    // Owns all locking — call with no lock held.
    void arm_next_after_stop(const std::string& stopped_uuid, bool was_manual);

    // Arm the very first playable item when a project opens and nothing is
    // armed or playing, so the operator's first GO fires without a click.
    // Gated on settings.autoCueNextWithoutEndBehavior. Call with no lock held.
    void arm_first_item_on_open();

    // True when the item's cue is currently on air (Playing, FadingIn or
    // Paused). The automatic advance paths (Start Next, crossfade,
    // end-behaviour "next") use this to avoid restarting a next item the
    // operator already started manually. Groups have no cue → false.
    bool item_on_air(const std::string& uuid);

public:
    // ---- Event system (#84) — see liveplay/events/events.hpp ----
    // Every plugin's schema, for GET /api/events/plugins.
    json event_plugins() const;
    // The project's connections (document root "eventConnections").
    json event_connections() const;
    // Replace them; returns the stored list (malformed entries dropped).
    json set_event_connections(const json& connections);
    // `connections` as an API token may see them: an HTTP connection's header
    // values hidden, names kept. Sent back unchanged, hidden values keep the
    // stored ones (the store paths check), so a round trip loses nothing.
    static json redact_event_connections(json connections);
    // Fire one event now, for the Test buttons. `draft_connection`, when an
    // object, is used instead of looking event.connectionId up: it lets the
    // connection editor test settings it hasn't saved.
    events::Result test_event(const json& event, const json& draft_connection,
                              const std::string& item_uuid);
    // Called (no lock held, from a dispatcher thread) after every event runs,
    // with { itemUuid, eventId, trigger, plugin, action, ok, error? }.
    void set_event_fired_broadcaster(std::function<void(const json&)> cb);
    // Called with the connection list whenever a connection's sign-in state
    // changes on its own (a 401, a success after one).
    void set_connections_broadcaster(std::function<void(const json&)> cb);
    // Re-derives which connections need a sign-in after the items changed
    // (an event's own credentials entered, or the last event that lacked them
    // gone), and tells every client when that moved.
    void refresh_connection_auth();
    // A plugin's live option list (events::Plugin::options) for the connection
    // `connection_id`, or `draft_connection` when that is an object. Returns
    // { options: [...], error?: "..." }.
    json event_options(const std::string& plugin, const std::string& source,
                       const std::string& connection_id, const json& draft_connection,
                       const json& values);
    // Devices a plugin finds on the network: [{ label, name, config }].
    json event_discover(const std::string& plugin, std::chrono::milliseconds budget);

    // ---- The Remote pane (liveplay/core/remote_controls.hpp) ----
    // The show's Remote layout { columns, controls }, checked; an empty one
    // when the show has none.
    json remote_layout() const;
    // Replace it; returns what's stored.
    json set_remote_layout(const json& layout);
    // Press an action control: its steps, in order, now. Every step runs even
    // when one fails (a desk that is off mustn't stop the lights); the result
    // names the first failure. Only through connections marked `remote`.
    events::Result fire_remote(const std::string& control_id);
    // Move a level control (Remote fader). Returns at once (RemoteLevels::set).
    void set_remote_level(const std::string& control_id, std::optional<double> db,
                          std::optional<bool> muted,
                          const std::string& client = {}, std::int64_t seq = 0);
    // A client opened (true) or closed (false) a Remote pane. Opening returns
    // the full remote_levels frame for that client; closing returns null.
    json watch_remote_levels(bool on);
    // The full remote_levels frame, without changing who is watching.
    json remote_levels_snapshot() const;
    // Where remote_levels frames go (no lock held, from RemoteLevels' threads).
    void set_remote_levels_broadcaster(std::function<void(const json&)> cb);

    // ---- Verbs for the LivePlay event plugin (events::Host) ----
    // Pause / resume a loaded item's cue. False when it has none.
    bool pause_item(const std::string& uuid);
    bool resume_item(const std::string& uuid);
    // A playing cue's level relative to its item's own volume, in dB: 0 as
    // set, negative when ducked. nullopt when it isn't playing.
    std::optional<double> cue_level_offset_db(const std::string& uuid);
    bool set_cue_level_offset_db(const std::string& uuid, double offset_db);
    // A bus's fader heard at once, not saved: the in-between steps of a fade.
    bool set_bus_gain_live(const std::string& id, float db);
    // document_["buses"], and the logical outputs a bus can be routed to.
    json buses_document() const;
    std::vector<std::string> output_names() const;
    // Fan a doc_patch out to every client (the ui-state broadcaster).
    void notify_clients(const json& patch);
    // The engine's master gain; `notify` sends master_gain_changed.
    double master_gain_db() const;
    void set_master_gain_db(float db, bool notify);

    // Install a callback invoked whenever the "Up Next" override changes for
    // ANY reason (client request or server-side arming). The control server
    // installs this to fan the change out to every client as a next_item_set
    // doc_patch, so server-initiated arming (#28 auto-cue, first-item, wrap) is
    // mirrored by all clients instead of being decided per-client. Called with
    // no ProjectState lock held.
    void set_next_item_broadcaster(std::function<void(const std::string&)> cb);

    // Invoked (no lock held) whenever an active preview stops for any reason,
    // so every client drops its "previewing" state (#60).
    void set_preview_stopped_broadcaster(std::function<void()> cb);

private:
    std::function<void()> preview_stopped_broadcaster_;
    std::function<void(const json&)> event_fired_broadcaster_;
    // event_connections_changed, when a connection's sign-in state moves.
    std::function<void(const json&)> connections_broadcaster_;
    // Connections that need the operator to sign in again (F-23): id →
    // "missing" (a secret sealed on another machine, or never given) or
    // "rejected" (the device answered 401/403). Not saved; shown to clients
    // as each connection's `auth`. Under mutex_.
    std::map<std::string, std::string> connection_auth_;
    // The connections with their `auth` filled in. Under mutex_.
    json connections_with_auth_locked() const;
    // Re-derives "missing" from the document, and drops "rejected" for any
    // connection whose secrets `before` shows were changed. Under mutex_.
    void refresh_connection_auth_locked(const json& before = json());
    // Seals every secret in `doc` for disk, bound to its connection, address
    // and header / opens every sealed one (what can't be opened stays sealed
    // and its connection asks for a sign-in). A secret that can't be sealed
    // (no usable key) is written as a mask, never as plain text (R2-03); the
    // return value counts them.
    static int seal_secrets(json& doc);
    static void open_secrets(json& doc);
    // Each HTTP event's own headers as they were a moment ago, by event id,
    // so Undo of a delete gets the event's own credential back (R2-19).
    // Under mutex_.
    std::unordered_map<std::string, RecentEventSecret> recent_event_secrets_;
    std::function<void(const std::string&)> next_item_broadcaster_;
    std::function<void(const json&)> ui_state_broadcaster_;

    // Backward-compat translator: takes a legacy 1.x project document and
    // produces a v2-flavoured one with the equivalent routing matrix.
    json upgrade_legacy_document(const json& legacy) const;
    bool is_legacy_document(const json& doc) const;

    // Recognise the *client*-flavoured project document (camelCase, has
    // "items" with uuid/displayName, etc.) as written by the Electron client.
    bool is_client_document(const json& doc) const;

    // Build an initial empty document with default theme + empty sections.
    static json default_empty_document();

    // Unload the engine cues whose audio item is no longer in the document
    // (removed, or no longer audio). Caller MUST hold mutex_. Touches no file:
    // a stat on a dead share takes ~21 s on Windows and can hang for good on
    // an NFS hard mount, and every request waits on mutex_ meanwhile (#21).
    // (It replaced mirror_items_to_engine_locked, which also decoded every
    // unloaded item — a missing file included — under the lock.)
    void unload_gone_cues_locked();

    // Load the document's audio into the engine on a worker thread (the load
    // thread). The caller's mutex is released first. Sets loading_audio_=true
    // for the duration. Used by load() so the document is returned to the
    // client immediately and audio loading proceeds in the background.
    void start_async_mirror();

    // ---- Single-item async audio load (#43, #21) ------------------------------
    // add_item() / update_item() used to decode under mutex_, so ONE new file
    // blocked every other request (play_item, stop, state, WS/HTTP handlers)
    // for its full duration. Instead they now reserve the CueId under the lock,
    // register a placeholder CueMeta, and hand the work to a background loader
    // thread which publishes the finished cue afterwards. Finding the file is
    // part of that work, for the same reason (#21).

    // Reserve a cue id for `uuid`, register the placeholder CueMeta, and queue
    // the load. Caller MUST hold mutex_. Returns the reserved id, or empty when
    // the item names no media. `item` is the document node: its mediaPath /
    // mediaServerPath are resolved by the loader, its display name / duration
    // seed the placeholder, and it is re-read when the load lands.
    audio::CueId begin_item_load_locked(const std::string& uuid, const json& item);

    // Loader thread body: decode queued items and publish them.
    void loader_loop();
    void stop_loaders();

    // Apply one document item's engine-visible properties (gain, fades,
    // out point, LTC) to its PlaybackItem. Caller must hold mutex_. Shared by
    // the load thread and the loader's publish step so the two paths can't
    // drift apart.
    void apply_item_properties_locked(const json& item, const audio::CueId& cue);

    // Block until `uuid`'s queued decode has finished (or `timeout` elapses).
    // Call with NO lock held. Returns true if the item is no longer pending.
    // Only ever waits on that one item — unrelated requests are untouched.
    bool wait_for_item_load(const std::string& uuid,
                            std::chrono::milliseconds timeout);

    struct LoadRequest {
        std::string           uuid;
        audio::CueId          cue_id;
        std::filesystem::path path;          // found by the loader, from these:
        std::string           media_path;    // the item's mediaPath
        std::string           server_path;   // its mediaServerPath
        std::string           folder;        // the project's folderPath
    };
    std::deque<LoadRequest>         load_queue_;
    std::unordered_set<std::string> pending_load_uuids_;
    std::mutex                      loader_mutex_;      // guards both of the above
    std::condition_variable         loader_cv_;         // work available
    std::condition_variable         loader_done_cv_;    // a pending load finished
    std::thread                     loader_thread_;
    bool                            loaders_stop_ = false;

    // Walk the items tree calling `visit(item_json, parent_uuid)` for each.
    static void for_each_item(json& doc,
                              const std::function<void(json& /*item*/,
                                                       const std::string& /*parent_uuid*/)>& visit);

    // Return the uuid of the item that should play *after* `current_uuid`,
    // based on its endBehavior. Empty string if there isn't a deterministic
    // next item (e.g. "nothing"). Used for cache pre-warming. Caller must
    // hold mutex_.
    std::string resolve_next_item_locked(const std::string& current_uuid) const;

    // Resolve an index *path* (array of child indices, as produced by the
    // client's endBehavior.targetIndex / findItemByIndex) to the uuid of the
    // item it points at. Descends into group `children` at each level. Empty
    // string if the path is out of range. Caller must hold mutex_.
    std::string resolve_index_path_locked(const std::vector<int>& path) const;

    // Uuid of the first audio item in document order (depth-first through
    // groups), or empty if the playlist has no audio items. Caller must hold
    // mutex_. Used by the server-side "Up Next" arming.
    std::string first_playable_item_uuid_locked() const;

    // Every playlist item uuid in the client's flat selection order: each node
    // followed by its children, depth-first. Groups are included (they are
    // selectable and triggerable). Caller must hold mutex_.
    std::vector<std::string> flat_item_uuids_locked() const;

    // Re-apply the in-memory state to the AudioEngine (post-load or reset).
    void apply_to_engine_locked();

    // Point media_root_ at the current project's "media" subfolder, derived
    // from document_["folderPath"]. This keeps every uploaded / copied media
    // file inside the project folder so the project stays fully portable, and
    // guarantees the server never reads or writes media outside that folder.
    // No-op when folderPath is empty (unsaved project). Caller must hold mutex_.
    void update_media_root_from_folder_locked();

    // Point document_["folderPath"] at the directory the .liveplay file
    // actually sits in, then re-anchor media_root_ from it.
    //
    // The project folder is a property of WHERE THE FILE IS, not of what the
    // file says — a machine fact, not a show one — so the document does not own
    // it and the saved file no longer carries it. Everything that learns the
    // file's location (load, save-as) calls this, and nothing else writes the
    // field. Until a project has a file path, the client's own folderPath
    // stands: that is the new-project case, where the folder has been chosen
    // but nothing has been written yet. Caller must hold mutex_.
    void reanchor_folder_path_locked();
};

} // namespace liveplay::core
