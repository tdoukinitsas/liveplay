#pragma once
// =============================================================================
// liveplay/events/plugin.hpp — the event plugin API
// -----------------------------------------------------------------------------
// Everything a plugin author needs, and nothing of the dispatcher. To write a
// plugin, read docs/EVENT_PLUGINS.md: it has the contract, a copy-paste
// template and the checklist. In short:
//
//   1. src/events/plugins/<name>.cpp: a class deriving from Plugin, plus
//      `std::unique_ptr<Plugin> make_<name>_plugin(Host&)`.
//   2. Declare the factory below and add it to builtin_plugins.cpp.
//   3. Add the .cpp to server/CMakeLists.txt.
// The client needs no change: it renders every form from schema().
// =============================================================================
#include <nlohmann/json.hpp>

#include <chrono>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace liveplay::events {

using json = nlohmann::json;

// What fired the event: the source of {placeholders} and of the event_fired
// feedback. Read-only for plugins.
struct FireContext {
    std::string item_uuid;   // "" for a test fire with no item
    std::string item_name;
    std::string event_id;
    std::string trigger;     // time | start | end | pause | resume | test
    double      time = 0.0;  // the marker's file time, for "time" events
    // The cues whose events led straight here, oldest first, ending with
    // item_uuid. An event fired by the sequencer or the operator starts a new
    // chain; one fired because another event played or stopped its cue
    // extends it. Playing a cue already in it would start an endless loop.
    std::vector<std::string> chain;
};

// One unit of work, already resolved. The plugin never looks anything up in
// the project: the connection's config and the options arrive here with every
// {placeholder} filled in.
struct Job {
    std::string plugin;
    std::string action;                        // one of your schema's action ids
    json        options    = json::object();   // values of that action's fields
    json        connection = json::object();   // values of your connectionFields ({} if none)
    std::string connection_id;                 // which connection that is ("" if none)
    FireContext ctx;
};

// What happened. A failure's `error` is shown to the operator next to the
// event, so write it for them: "MIDI output 'loopMIDI Port' not found", not
// "openPort: -1".
struct Result {
    bool        ok = true;
    std::string error;
    // A failure that needs the operator to sign in again: "missing" (no
    // usable credential to send) or "rejected" (the device refused it, e.g.
    // HTTP 401/403). The connection is flagged and the clients prompt.
    std::string auth;
    static Result fail(std::string why) { return Result{false, std::move(why), {}}; }
    static Result auth_failed(std::string why, std::string kind) {
        return Result{false, std::move(why), std::move(kind)};
    }
};

// What a plugin may ask of LivePlay itself. Thread-safe; each call may block
// briefly (playing a cue waits for its decode). Grows as plugins need more;
// keep additions small and verb-shaped.
class Host {
public:
    virtual ~Host() = default;
    // Fire an item the way GO / a cart button does (groups, toggles included).
    virtual bool play_item(const std::string& uuid) = 0;
    // Stop an item (or everything in a group) with its own stop fade.
    virtual bool stop_item(const std::string& uuid) = 0;
    // Stop All, with the project's Stop All fade, or with `cue_fades` each cue
    // over its own Stop fade (at once for one that has none).
    virtual void stop_all(bool cue_fades = false) = 0;
    // Pause / resume an item that is loaded. False when it has no cue.
    virtual bool pause_item(const std::string& uuid) = 0;
    virtual bool resume_item(const std::string& uuid) = 0;
    // Arm an item as "Up Next", as the operator does.
    virtual bool arm_next(const std::string& uuid) = 0;
    // A playing cue's level relative to its own volume, in dB: 0 = as set,
    // negative = ducked. nullopt when it isn't playing. Setting it changes
    // only the playing cue, never the item's saved volume.
    virtual std::optional<double> cue_offset_db(const std::string& uuid) = 0;
    virtual bool set_cue_offset_db(const std::string& uuid, double db) = 0;

    // ---- The mixer ----
    // The project's buses as the document holds them: [{ id, name, gainDb,
    // mute, pan, sends: [{ id, levelDb, tap }], output: { type, target },
    // dsp, master, preview }].
    virtual json buses() = 0;
    // Logical output names a bus can be routed to.
    virtual std::vector<std::string> outputs() = 0;
    // For the steps of a fade: gainDb, pan, dsp, or one send as
    // "send": { id, levelDb }, heard at once but neither saved nor sent to the
    // clients. Follow with patch_bus at the end.
    virtual bool set_bus_live(const std::string& id, const json& patch) = 0;
    // The change at the end of a fade (any PATCH /api/buses field), sent to
    // every client. Live only: the project is saved with the operator's own
    // values, since events move the show's state, not the show. Returns "" or
    // why the mixer refused it.
    virtual std::string patch_bus(const std::string& id, const json& patch) = 0;
    // Settings > Playback "Stopped cues use their own Stop button fade" (#85):
    // read it, or change it (sent to every client; live only, like patch_bus:
    // the project keeps the operator's setting).
    virtual bool stops_use_item_fade() = 0;
    virtual void set_stops_use_item_fade(bool on) = 0;
    // Master gain; `final` sends the change to the clients (not every step of a fade).
    virtual double master_gain_db() = 0;
    virtual void set_master_gain_db(double db, bool final) = 0;
};

// A device found on the network by Plugin::discover().
struct Discovered {
    std::string label;                 // "Thomas's XR12 — XR12 at 192.168.1.105"
    std::string name;                  // suggested connection name ("Thomas's XR12")
    json        config = json::object();   // values for your connectionFields
};

// A live option list for a field with "optionsFrom" (Plugin::options()).
struct OptionsResult {
    json        options = json::array();   // [{ "value", "label" }, ...]
    // Shown under the field when set. Return whatever options you still can
    // (static ones, without names) alongside it: a show must stay editable
    // with the device switched off.
    std::string error;
};

// ---- Live levels (the Remote pane) -------------------------------------------
// A level an operator moves by hand from the Remote pane: an X Air channel's
// fader, a bus send. A plugin declares the kinds it has in its schema under
// "levels" (docs/EVENT_PLUGINS.md, "Live levels"); the pane draws a fader for
// each control that uses one, sends what the operator moves to set_level(), and
// follows the device through read_levels().

// What a level control points at: one of the schema's "levels" ids, and the
// values of that kind's fields (which strip, which send).
struct LevelTarget {
    std::string kind;
    json        options = json::object();
};

// Where a level is now. nullopt: the device didn't say (or, for `muted`, the
// target has no mute, as a send hasn't).
struct LevelValue {
    std::optional<double> db;
    std::optional<bool>   muted;
};

struct LevelsRead {
    std::vector<LevelValue> values;   // one per target, in order
    std::string             error;    // the device didn't answer at all
};

class Plugin {
public:
    virtual ~Plugin() = default;

    // Stable id, stored in every saved event ("osc"). Never change it.
    virtual std::string id() const = 0;

    // The schema the client builds its forms from (format: docs/EVENT_PLUGINS.md,
    // "Schema"). Its "id" must equal id(). Called on every GET
    // /api/events/plugins, so it may list live things (MIDI ports), but keep
    // it cheap and never let it throw for a missing device.
    virtual json schema() const = 0;

    // Carry out one job. Runs on this plugin's own lane (one thread, jobs in
    // order) AND on REST threads for the Test buttons, so it must be
    // thread-safe: guard any state you keep. May block for a bounded time (a
    // network round trip with a timeout); never wait indefinitely. Exceptions
    // are caught and reported as failures, but prefer returning Result::fail.
    virtual Result execute(const Job& job) = 0;

    // Release sockets, ports and threads. Called once at shutdown, after the
    // last execute() has returned. Optional.
    virtual void stop() {}

    // The show was closed or another one opened: drop whatever the old show
    // still has under way (a fade, say), or it carries on into the new one.
    // Unlike stop(), the plugin keeps working afterwards. Optional.
    virtual void reset() {}

    // ---- Optional capabilities (docs/EVENT_PLUGINS.md, "Capabilities") ----

    // Find devices on the network for the connection editor's "Find on
    // network" button. Declare it with "discoverable": true in the schema.
    // Return within `budget`; runs on a REST thread.
    virtual std::vector<Discovered> discover(std::chrono::milliseconds budget) {
        (void)budget;
        return {};
    }

    // Options for a field declared with "optionsFrom": "<source>", read live
    // from the device: strip names, snapshot names, the parameters of the
    // effect loaded in a slot. `connection` is the connection's config (the
    // draft one while it's being edited); `values` holds the form's other
    // values, so a list can depend on them (declare "dependsOn"). Runs on a
    // REST thread; keep it to a bounded wait.
    virtual OptionsResult options(const std::string& source, const json& connection,
                                  const json& values) {
        (void)connection; (void)values;
        OptionsResult r;
        r.error = "no option source '" + source + "'";
        return r;
    }

    // Move a live level now: `db` (already under the kind's "maxFrom"),
    // `muted`, or both. Called often while a fader is dragged, from the
    // Remote service's one writer thread (never a lane), latest value first:
    // send and return, don't wait for an answer. A running fade on the same
    // level should give way to the hand on the fader. Declare the kinds in the
    // schema's "levels".
    virtual Result set_level(const json& connection, const LevelTarget& target,
                             std::optional<double> db, std::optional<bool> muted) {
        (void)connection; (void)target; (void)db; (void)muted;
        return Result::fail("this plugin has no live levels");
    }

    // Where each target is now, read from the device, so the Remote pane
    // follows a fader moved at the desk. Called a few times a second while a
    // Remote pane is open, from one watcher thread; keep the wait bounded (a
    // few hundred ms). Only for kinds declared with "feedback": true; the
    // others show what LivePlay last sent. `values` must hold one entry per
    // target, in order.
    virtual LevelsRead read_levels(const json& connection, const std::vector<LevelTarget>& targets) {
        (void)connection;
        LevelsRead r;
        r.values.resize(targets.size());
        r.error = "this plugin can't read levels";
        return r;
    }
};

using PluginFactory = std::unique_ptr<Plugin> (*)(Host& host);

// ---- Built-in plugins (builtin_plugins.cpp lists them) ----------------------
std::unique_ptr<Plugin> make_osc_plugin(Host& host);
std::unique_ptr<Plugin> make_midi_plugin(Host& host);
std::unique_ptr<Plugin> make_http_plugin(Host& host);
std::unique_ptr<Plugin> make_liveplay_plugin(Host& host);
std::unique_ptr<Plugin> make_xair_plugin(Host& host);

// Every plugin the server ships, in the order the client lists them.
const std::vector<PluginFactory>& builtin_plugins();

// ---- Schema helpers ---------------------------------------------------------
// field("port", "Port", "integer", {{"default", 8000}, {"min", 1}})
json field(const std::string& id, const std::string& label, const std::string& type,
           json extra = json::object());
// options_list({{"go", "GO"}, {"stop", "STOP"}}) → [{value, label}, ...]
json options_list(std::initializer_list<std::pair<const char*, const char*>> value_label);

// ---- Option accessors -------------------------------------------------------
// Read job.options / job.connection without trusting their types: a client
// may send "8000" for 8000, a hand-edited project anything at all. Each
// returns `def` when the key is missing or unusable.
std::string opt_string(const json& o, const char* key, const std::string& def = {});
double      opt_number(const json& o, const char* key, double def = 0.0);
// The option is there but isn't a usable number ("nan", "inf", "loud"). An
// action moving a level must refuse this: opt_number's default would turn a
// typo into a jump to that default, on a live fader.
bool        opt_number_invalid(const json& o, const char* key);
int         opt_int(const json& o, const char* key, int def = 0);
bool        opt_bool(const json& o, const char* key, bool def = false);

} // namespace liveplay::events
