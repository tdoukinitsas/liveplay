// ============================================================================
// project_state.cpp — see project_state.hpp.
// ============================================================================
#include "liveplay/core/project_state.hpp"
#include "liveplay/audio/device_name.hpp"
#include "liveplay/logger.hpp"
#include "liveplay/meta/metadata.hpp"
#include "liveplay/util/unicode_path.hpp"

#include "liveplay/core/show_tabs.hpp"
#include "liveplay/core/remote_controls.hpp"
#include "liveplay/core/secret_headers.hpp"
#include "liveplay/core/secrets.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <cmath>
#include <ctime>
#include <fstream>
#include <functional>
#include <future>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace liveplay::core {

namespace {
// A string field, or "" when it is absent or not a string. The credential
// helpers below run on every response and every save, so a malformed
// event (a "plugin" of null, say) must not throw out of them.
inline std::string str_of(const nlohmann::json& j, const char* key) {
    if (!j.is_object()) return {};
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

// Every HTTP header text in a show (F-01, F-23): each connection's and its
// presets', and every HTTP event's on items and cart-only items, at any depth.
// `fn(text_field, connection_id)` gets the JSON string node, to read or write.
void for_each_http_headers(json& doc,
                           const std::function<void(json&, const std::string&)>& fn) {
    if (!doc.is_object()) return;
    if (auto conns = doc.find("eventConnections"); conns != doc.end() && conns->is_array()) {
        for (auto& c : *conns) {
            if (!c.is_object() || str_of(c, "plugin") != "http") continue;
            const std::string id = str_of(c, "id");
            if (auto cfg = c.find("config"); cfg != c.end() && cfg->is_object()) {
                if (auto h = cfg->find("headers"); h != cfg->end() && h->is_string()) fn(*h, id);
            }
            if (auto ps = c.find("presets"); ps != c.end() && ps->is_array()) {
                for (auto& p : *ps) {
                    if (!p.is_object()) continue;
                    if (auto o = p.find("options"); o != p.end() && o->is_object()) {
                        if (auto h = o->find("headers"); h != o->end() && h->is_string()) fn(*h, id);
                    }
                }
            }
        }
    }
    std::function<void(json&)> items = [&](json& arr) {
        if (!arr.is_array()) return;
        for (auto& it : arr) {
            if (!it.is_object()) continue;
            if (auto evs = it.find("events"); evs != it.end() && evs->is_array()) {
                for (auto& ev : *evs) {
                    if (!ev.is_object() || str_of(ev, "plugin") != "http") continue;
                    const std::string id = ev.contains("connectionId") && ev["connectionId"].is_string()
                                               ? ev["connectionId"].get<std::string>() : std::string{};
                    if (auto o = ev.find("options"); o != ev.end() && o->is_object()) {
                        if (auto h = o->find("headers"); h != o->end() && h->is_string()) fn(*h, id);
                    }
                }
            }
            if (auto ch = it.find("children"); ch != it.end()) items(*ch);
        }
    };
    if (auto it = doc.find("items"); it != doc.end()) items(*it);
    if (auto it = doc.find("cartOnlyItems"); it != doc.end()) items(*it);
}

// An HTTP connection's base URL, as compared for "still the same destination"
// (secrets::normalise_base_url): "host:80", "http://host" and "HTTP://Host/"
// are one destination, as the HTTP plugin sends them.
std::string base_url_of(const json& c) {
    if (!c.is_object()) return {};
    const auto config = c.find("config");
    if (config == c.end() || !config->is_object()) return {};
    const auto b = config->find("baseUrl");
    if (b == config->end() || !b->is_string()) return {};
    return secrets::normalise_base_url(b->get<std::string>());
}

// Where each connection in `doc` goes: id → {plugin, normalised base URL}.
std::unordered_map<std::string, std::pair<std::string, std::string>> destinations_of(const json& doc) {
    std::unordered_map<std::string, std::pair<std::string, std::string>> out;
    const auto conns = doc.is_object() ? doc.find("eventConnections") : doc.end();
    if (!doc.is_object() || conns == doc.end() || !conns->is_array()) return out;
    for (const auto& c : *conns) {
        const std::string id = str_of(c, "id");
        if (!id.empty()) out[id] = {str_of(c, "plugin"), base_url_of(c)};
    }
    return out;
}

// Every sealed value anywhere under `j` (a document, an item, a connection
// list, an event) turned into the mask. A sealed value only ever comes from a
// show file; one that arrives in a request body was copied out of one, and is
// never opened (R2-02): as a mask it means "as stored", which the
// destination-checked restore then decides.
void neutralise_sealed(json& j) {
    if (j.is_array()) { for (auto& x : j) neutralise_sealed(x); return; }
    if (!j.is_object()) return;
    for (auto it = j.begin(); it != j.end(); ++it) {
        json& v = it.value();
        if (it.key() == "headers" && v.is_string()) {
            const std::string text = v.get<std::string>();
            if (text.find(secrets::kSealedFamily) == std::string::npos) continue;
            v = secrets::map_secret_values(text, [](const std::string& value) {
                return secrets::is_sealed(value) ? std::string{secrets::kMask} : value;
            });
        } else if (v.is_structured()) {
            neutralise_sealed(v);
        }
    }
}

// The stored secrets of every HTTP event bound to a connection whose
// destination changed or that is gone, turned into masks (R2-01). An event's
// own credential was given for that connection's address; when someone points
// the connection elsewhere (or deletes it and makes another with the same id)
// it must not follow. The event then asks for a sign-in, as on another machine.
// Returns how many header texts changed.
int mask_moved_event_secrets(json& doc, const json& before_connections, const json& after_connections) {
    const auto before = destinations_of(json{{"eventConnections", before_connections}});
    const auto after  = destinations_of(json{{"eventConnections", after_connections}});
    std::unordered_set<std::string> moved;
    for (const auto& [id, dest] : before) {
        const auto now = after.find(id);
        if (now == after.end() || now->second != dest) moved.insert(id);
    }
    if (moved.empty()) return 0;
    int changed = 0;
    std::function<void(json&)> items = [&](json& arr) {
        if (!arr.is_array()) return;
        for (auto& it : arr) {
            if (!it.is_object()) continue;
            if (auto evs = it.find("events"); evs != it.end() && evs->is_array()) {
                for (auto& ev : *evs) {
                    if (!ev.is_object() || str_of(ev, "plugin") != "http" ||
                        !moved.count(str_of(ev, "connectionId")))
                        continue;
                    auto o = ev.find("options");
                    if (o == ev.end() || !o->is_object()) continue;
                    auto h = o->find("headers");
                    if (h == o->end() || !h->is_string()) continue;
                    const std::string text = h->get<std::string>();
                    const std::string masked = secrets::map_secret_values(text, [](const std::string&) {
                        return std::string{secrets::kMask};
                    });
                    if (masked != text) { *h = masked; ++changed; }
                }
            }
            if (auto ch = it.find("children"); ch != it.end()) items(*ch);
        }
    };
    if (doc.contains("items")) items(doc["items"]);
    if (doc.contains("cartOnlyItems")) items(doc["cartOnlyItems"]);
    return changed;
}

// Masked event headers in `items` (an item list, or one item) put back from
// what `stored_doc` holds, in this order:
//   1. the same event, by id;
//   2. the event it was copied from (`copiedFrom`, sent by paste and
//      duplicate, and always removed here);
//   3. its own value from a moment ago (`recent`: an event deleted and then
//      put back by Undo, R2-19);
//   4. another HTTP event or preset on the same connection, but only where
//      they all agree on that header's value: two principals on one connection
//      leave the mask (and a sign-in) rather than lend one the other's.
// Only onto an event on the same connection, and only while that connection
// goes where it went (`new_doc`'s connections against `stored_doc`'s): a
// secret never follows an event to another destination.
void restore_item_secrets(json& items, const json& stored_doc, const json& new_doc,
                          const std::unordered_map<std::string, RecentEventSecret>* recent = nullptr) {
    const bool has_mask = items.dump().find(secrets::kMask) != std::string::npos;
    // copiedFrom is an instruction, never part of the show.
    std::function<void(json&)> strip = [&](json& it) {
        if (it.is_array()) { for (auto& x : it) strip(x); return; }
        if (!it.is_object()) return;
        if (auto evs = it.find("events"); evs != it.end() && evs->is_array())
            for (auto& ev : *evs) if (ev.is_object()) ev.erase("copiedFrom");
        if (auto ch = it.find("children"); ch != it.end()) strip(*ch);
    };
    if (!has_mask) { strip(items); return; }
    const auto base_url_in = [](const json& doc, const std::string& id) {
        const auto conns = doc.find("eventConnections");
        if (conns == doc.end() || !conns->is_array()) return std::string{"\x1f"};
        for (const auto& c : *conns)
            if (str_of(c, "id") == id) return base_url_of(c);
        return std::string{"\x1f"};   // no such connection: nothing matches
    };
    std::unordered_map<std::string, std::pair<std::string, std::string>> by_event;   // id → {connection, headers}
    std::unordered_map<std::string, std::vector<std::string>> by_connection;
    std::function<void(const json&)> index = [&](const json& arr) {
        if (!arr.is_array()) return;
        for (const auto& it : arr) {
            if (!it.is_object()) continue;
            if (auto evs = it.find("events"); evs != it.end() && evs->is_array()) {
                for (const auto& ev : *evs) {
                    if (!ev.is_object() || str_of(ev, "plugin") != "http") continue;
                    const auto o = ev.find("options");
                    if (o == ev.end() || !o->is_object()) continue;
                    const auto hv = o->find("headers");
                    if (hv == o->end() || !hv->is_string() || hv->get<std::string>().empty()) continue;
                    const std::string h = hv->get<std::string>();
                    by_event[str_of(ev, "id")] = {str_of(ev, "connectionId"), h};
                    if (ev.contains("connectionId") && ev["connectionId"].is_string())
                        by_connection[ev["connectionId"].get<std::string>()].push_back(h);
                }
            }
            if (auto ch = it.find("children"); ch != it.end()) index(*ch);
        }
    };
    if (auto it = stored_doc.find("items"); it != stored_doc.end()) index(*it);
    if (auto it = stored_doc.find("cartOnlyItems"); it != stored_doc.end()) index(*it);
    // A preset's headers too: an event detached from a preset carries what its
    // client was shown of the preset's.
    if (auto conns = stored_doc.find("eventConnections"); conns != stored_doc.end() && conns->is_array()) {
        for (const auto& c : *conns) {
            if (str_of(c, "plugin") != "http" || !c.contains("presets") || !c["presets"].is_array()) continue;
            for (const auto& p : c["presets"]) {
                const auto o = p.find("options");
                if (o == p.end() || !o->is_object()) continue;
                const std::string h = str_of(*o, "headers");
                if (!h.empty()) by_connection[str_of(c, "id")].push_back(h);
            }
        }
    }
    std::function<void(json&)> visit = [&](json& it) {
        if (it.is_array()) { for (auto& x : it) visit(x); return; }
        if (!it.is_object()) return;
        if (auto evs = it.find("events"); evs != it.end() && evs->is_array()) {
            for (auto& ev : *evs) {
                if (!ev.is_object()) continue;
                const std::string copied_from = str_of(ev, "copiedFrom");
                ev.erase("copiedFrom");
                if (str_of(ev, "plugin") != "http") continue;
                auto o = ev.find("options");
                if (o == ev.end() || !o->is_object()) continue;
                auto h = o->find("headers");
                if (h == o->end() || !h->is_string()) continue;
                std::string text = h->get<std::string>();
                if (text.find(secrets::kMask) == std::string::npos) continue;
                const std::string conn = str_of(ev, "connectionId");
                const std::string dest = base_url_in(new_doc, conn);
                // No such connection (on either side) is never "the same place".
                if (conn.empty() || dest == "\x1f" || base_url_in(stored_doc, conn) != dest) continue;
                for (const std::string& source : {str_of(ev, "id"), copied_from}) {
                    if (source.empty() || text.find(secrets::kMask) == std::string::npos) continue;
                    if (auto s = by_event.find(source); s != by_event.end() && s->second.first == conn)
                        text = secrets::restore_headers(text, s->second.second);
                }
                if (recent && text.find(secrets::kMask) != std::string::npos) {
                    for (const std::string& source : {str_of(ev, "id"), copied_from}) {
                        if (source.empty()) continue;
                        const auto r = recent->find(source);
                        if (r != recent->end() && r->second.connection == conn && r->second.base_url == dest)
                            text = secrets::restore_headers(text, r->second.headers);
                    }
                }
                if (text.find(secrets::kMask) != std::string::npos) {
                    if (auto c = by_connection.find(conn); c != by_connection.end())
                        text = secrets::restore_headers_unique(text, c->second);
                }
                *h = text;
            }
        }
        if (auto ch = it.find("children"); ch != it.end()) visit(*ch);
    };
    visit(items);
}

// What each HTTP event in `doc` holds now, for restore_item_secrets' step 3:
// remembered for a few minutes after every change, so an event deleted and
// put back (Undo) gets its own credential back rather than a neighbour's.
void remember_event_secrets(const json& doc,
                            std::unordered_map<std::string, RecentEventSecret>& recent) {
    const auto now  = std::chrono::steady_clock::now();
    const auto keep = std::chrono::minutes{5};
    for (auto it = recent.begin(); it != recent.end();)
        it = now - it->second.at > keep ? recent.erase(it) : std::next(it);
    const auto dests = destinations_of(doc);
    std::function<void(const json&)> index = [&](const json& arr) {
        if (!arr.is_array()) return;
        for (const auto& it : arr) {
            if (!it.is_object()) continue;
            if (auto evs = it.find("events"); evs != it.end() && evs->is_array()) {
                for (const auto& ev : *evs) {
                    if (!ev.is_object() || str_of(ev, "plugin") != "http") continue;
                    const std::string id = str_of(ev, "id"), conn = str_of(ev, "connectionId");
                    const auto o = ev.find("options");
                    if (id.empty() || conn.empty() || o == ev.end() || !o->is_object()) continue;
                    const std::string h = str_of(*o, "headers");
                    if (h.empty() || h.find(secrets::kMask) != std::string::npos) continue;
                    const auto d = dests.find(conn);
                    recent[id] = RecentEventSecret{conn, d == dests.end() ? std::string{"\x1f"} : d->second.second,
                                                   h, now};
                }
            }
            if (auto ch = it.find("children"); ch != it.end()) index(*ch);
        }
    };
    if (doc.is_object()) {
        if (auto it = doc.find("items"); it != doc.end()) index(*it);
        if (auto it = doc.find("cartOnlyItems"); it != doc.end()) index(*it);
    }
    while (recent.size() > 2000) recent.erase(recent.begin());
}

// The tab run a trigger_item() call on this thread belongs to (see
// SequencedItem::run_tab). Set for the length of the call that starts a tab's
// cue, or advances from a cue of a run, so play_item() can stamp the cue it
// starts. A thread_local because those calls nest (group → child → play_item)
// on the calling thread and never hop threads.
thread_local std::string t_run_tab;
struct RunTabScope {
    std::string saved;
    explicit RunTabScope(std::string tab) : saved(std::move(t_run_tab)) { t_run_tab = std::move(tab); }
    ~RunTabScope() { t_run_tab = std::move(saved); }
    RunTabScope(const RunTabScope&) = delete;
    RunTabScope& operator=(const RunTabScope&) = delete;
};

inline std::string id_to_string(const audio::CueId& id)          { return id.value; }
inline std::string id_to_string(const audio::MixerChannelId& id) { return id.value; }
inline std::string id_to_string(const audio::DeviceId& id)       { return id.value; }

// Type-safe JSON field read. Unlike nlohmann's .value<T>()/.at().get<T>(),
// this never throws on a wrong-typed (or null) field — it returns `def`
// instead. Malformed project fields (e.g. a number where a string is
// expected) would otherwise throw nlohmann::type_error uncaught through the
// network layer. 
template <class T>
T json_get_or(const nlohmann::json& j, const char* key, const T& def) noexcept {
    try {
        if (auto it = j.find(key); it != j.end() && !it->is_null())
            return it->get<T>();
    } catch (...) {}
    return def;
}

// An item's two fade-outs, from its document fields. One owner for the rule,
// because three mirror paths each carried their own copy and one had drifted.
//
//   end fade  (EOF / out-point) = max(stopFade, fadeOutDuration) -- unchanged
//             from 2.4, so an existing show ends every cue exactly as before.
//   stop fade (the Stop button) = manualStopFade when the item has one (#56),
//             else the same legacy max -- so a show that relied on stopFade to
//             make its Stop button fade keeps doing so until someone sets the
//             new field.
void apply_item_fade_outs(audio::PlaybackItem& cue, const nlohmann::json& item) {
    const double stop_fade = std::max(0.0, json_get_or(item, "stopFade", 0.0));
    const double fade_out  = std::max(0.0, json_get_or(item, "fadeOutDuration", 0.0));
    const double end_fade  = std::max(stop_fade, fade_out);
    const auto to_ms = [](double sec) {
        return std::chrono::milliseconds{static_cast<long long>(sec * 1000.0)};
    };
    cue.set_fade_out(to_ms(end_fade));
    if (auto it = item.find("manualStopFade"); it != item.end() && it->is_number())
        cue.set_stop_fade(to_ms(std::max(0.0, it->get<double>())));
}

// An item's volume automation, from its document field:
//   volumeAutomation: { enabled: bool, points: [{ t: seconds, db: number }] }
// `t` is source-file time; `db` at or below -60 is silence (the rules live in
// audio/gain_envelope.hpp). Absent, disabled or empty = no automation, so a
// show saved before 2.6 plays exactly as it did. Bypassing keeps the points in
// the document; only the engine stops hearing them.
std::unique_ptr<audio::GainEnvelope> envelope_from_item(const nlohmann::json& item,
                                                         audio::SampleRate rate) {
    auto va = item.find("volumeAutomation");
    if (va == item.end() || !va->is_object()) return nullptr;
    if (!json_get_or(*va, "enabled", false)) return nullptr;
    auto pts = va->find("points");
    if (pts == va->end() || !pts->is_array() || pts->empty()) return nullptr;
    auto env = std::make_unique<audio::GainEnvelope>();
    env->points.reserve(pts->size());
    for (const auto& p : *pts) {
        if (!p.is_object()) continue;
        const auto t  = p.find("t");
        const auto db = p.find("db");
        if (t == p.end() || !t->is_number() || db == p.end() || !db->is_number()) continue;
        const double sec = std::max(0.0, t->get<double>());
        env->points.push_back({static_cast<std::uint64_t>(sec * static_cast<double>(rate)),
                               static_cast<float>(db->get<double>())});
    }
    if (env->points.empty()) return nullptr;
    return env;
}

void apply_item_envelope(audio::PlaybackItem& cue, const nlohmann::json& item) {
    cue.set_envelope(envelope_from_item(item, cue.desc().mix_sample_rate));
}

// A duck's attack / release (#78), from duckingBehavior.duckFadeIn / duckFadeOut
// in seconds. Absent = the 50 ms every level change took before 2.6.
std::chrono::milliseconds duck_ramp(const nlohmann::json& ducking, const char* key) {
    if (!ducking.is_object()) return audio::PlaybackItem::kDefaultGainRamp;
    auto it = ducking.find(key);
    if (it == ducking.end() || !it->is_number()) return audio::PlaybackItem::kDefaultGainRamp;
    // 60 s matches the longest Stop All fade: long, but never unstoppable.
    const double sec = std::clamp(it->get<double>(), 0.0, 60.0);
    return std::chrono::milliseconds{static_cast<long long>(sec * 1000.0)};
}

// Convert a Unix timestamp (seconds since epoch) to an ISO 8601 UTC string.
inline std::string unix_ts_to_iso(std::int64_t unix_sec) {
    const std::time_t t = static_cast<std::time_t>(unix_sec);
    std::tm tm_buf{};
#ifdef _WIN32
    gmtime_s(&tm_buf, &t);
#else
    gmtime_r(&t, &tm_buf);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S.000Z", &tm_buf);
    return std::string{buf};
}

// Return the current time as an ISO 8601 UTC string.
inline std::string now_iso() {
    const auto now = std::chrono::system_clock::now();
    return unix_ts_to_iso(
        static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                now.time_since_epoch()).count()));
}

// Read lastModified from a document, tolerating both ISO string and legacy
// Unix-timestamp integer formats. Returns "" if the field is absent or
// has an unexpected type.
inline std::string read_last_modified(const json& doc) {
    if (!doc.contains("lastModified")) return "";
    const auto& lm = doc["lastModified"];
    if (lm.is_string())          return lm.get<std::string>();
    if (lm.is_number_integer())  return unix_ts_to_iso(lm.get<std::int64_t>());
    if (lm.is_number_unsigned()) return unix_ts_to_iso(
                                     static_cast<std::int64_t>(lm.get<std::uint64_t>()));
    return "";
}

// ---------------------------------------------------------------------------
// Media path resolution
// ---------------------------------------------------------------------------
// An audio item can carry two file references:
//   • mediaPath       — RELATIVE to the project folder, e.g. "media/foo.mp3".
//                       Portable: it stays valid even after the whole project
//                       (the .liveplay file plus its media/ folder) is moved,
//                       because folderPath is rewritten to the file's real
//                       location on load.
//   • mediaServerPath — an ABSOLUTE path captured at import time. Handy while
//                       the project hasn't moved, but goes stale the instant
//                       the project is relocated.
//
// We therefore prefer the relative form whenever it actually points at a file
// on disk, and only fall back to the absolute mediaServerPath when the relative
// form is absent or missing. That makes moved projects — and legacy v1 projects
// (relative mediaPath, but a folderPath baked to the old location) — resolve
// correctly, while still honouring genuine out-of-folder references.
// `found`, when given, says whether the returned path exists (the stat has
// been made; a caller need not make it again on a dead share).
inline std::filesystem::path resolve_media_path(const json& item,
                                                const std::string& folder,
                                                bool* found = nullptr) {
    if (found) *found = false;
    std::string relative;
    if (item.contains("mediaPath") && item["mediaPath"].is_string()) {
        const std::string media_path = item["mediaPath"].get<std::string>();
        if (!media_path.empty()) {
            if (!folder.empty()) {
                relative = folder;
                if (relative.back() != '/' && relative.back() != '\\')
                    relative += '/';
            }
            relative += media_path;
        }
    }
    std::string server;
    if (item.contains("mediaServerPath") && item["mediaServerPath"].is_string())
        server = item["mediaServerPath"].get<std::string>();

    std::error_code ec;
    if (!relative.empty()) {
        const auto rel_path = util::utf8_to_path(relative);
        if (std::filesystem::exists(rel_path, ec)) { if (found) *found = true; return rel_path; }
    }
    if (!server.empty()) {
        const auto srv_path = util::utf8_to_path(server);
        if (std::filesystem::exists(srv_path, ec)) { if (found) *found = true; return srv_path; }
    }
    // Neither file exists. Return the portable relative form when we have one
    // (so the item still carries a sensible path to relocate later); otherwise
    // the absolute one.
    if (!relative.empty()) return util::utf8_to_path(relative);
    return server.empty() ? std::filesystem::path{} : util::utf8_to_path(server);
}

// Rewrite every audio item to reference its media RELATIVE to the project
// folder whenever the file actually lives inside that folder. The portable
// "media/<file>" mediaPath becomes the canonical reference and the absolute,
// import-time mediaServerPath is dropped, so a saved project never strands its
// media when moved. Genuine out-of-folder references (media that doesn't live
// under the project folder) are left untouched, absolute path and all.
inline void relativize_media_paths(json& doc) {
    const std::string folder = doc.value("folderPath", std::string{});
    if (folder.empty()) return;
    std::error_code ec;
    const auto folder_base =
        std::filesystem::weakly_canonical(util::utf8_to_path(folder), ec);
    const std::filesystem::path base = ec ? util::utf8_to_path(folder) : folder_base;

    // Rewrite a single absolute path that lives inside the project folder to
    // its portable "subdir/file" relative form. Returns nullopt when the path
    // is empty or genuinely outside the folder (left untouched by the caller).
    const auto relativize_inside = [&](const std::string& p)
            -> std::optional<std::string> {
        if (p.empty()) return std::nullopt;
        std::error_code ecc;
        const auto abs = std::filesystem::weakly_canonical(util::utf8_to_path(p), ecc);
        const auto target = ecc ? util::utf8_to_path(p) : abs;
        std::error_code ecr;
        const auto rel = std::filesystem::relative(target, base, ecr);
        if (ecr || rel.empty() || *rel.begin() == std::filesystem::path(".."))
            return std::nullopt;
        std::string rel_utf8 = util::path_to_utf8(rel);
        std::replace(rel_utf8.begin(), rel_utf8.end(), '\\', '/');
        return rel_utf8;
    };

    const std::function<void(json&)> visit = [&](json& item) {
        if (!item.is_object()) return;
        if (item.value("type", std::string{}) == "audio") {
            bool found = false;
            const auto resolved = resolve_media_path(item, folder, &found);
            if (!resolved.empty()) {
                // A file that isn't there has no links to resolve, so it is
                // compared as written: canonicalising it would ask a dead
                // share again (~21 s each on Windows).
                std::error_code ec2;
                const auto resolved_canon = found ? std::filesystem::weakly_canonical(resolved, ec2)
                                                  : resolved;
                const auto abs = ec2 ? resolved : resolved_canon;
                std::error_code ec3;
                const auto rel = found ? std::filesystem::relative(abs, base, ec3)
                                       : abs.lexically_relative(base);
                // Inside the project folder iff the relative path exists and its
                // first component isn't ".." (i.e. it doesn't climb back out).
                if (!ec3 && !rel.empty() && *rel.begin() != std::filesystem::path("..")) {
                    std::string rel_utf8 = util::path_to_utf8(rel);
                    std::replace(rel_utf8.begin(), rel_utf8.end(), '\\', '/');
                    item["mediaPath"] = rel_utf8;
                    item.erase("mediaServerPath");
                }
            }
            // Normalise the waveform sidecar path to the portable relative form
            // too, so a project moved to a new folder keeps resolving its
            // waveforms. Absolute paths that point outside the folder are left
            // as-is (genuine external reference).
            if (item.contains("waveformPath") && item["waveformPath"].is_string()) {
                if (auto relwf = relativize_inside(item["waveformPath"].get<std::string>()))
                    item["waveformPath"] = *relwf;
            }
        }
        if (item.value("type", std::string{}) == "group" &&
            item.contains("children") && item["children"].is_array()) {
            for (auto& ch : item["children"]) visit(ch);
        }
    };
    if (doc.contains("items") && doc["items"].is_array())
        for (auto& it : doc["items"]) visit(it);
    if (doc.contains("cartOnlyItems") && doc["cartOnlyItems"].is_array())
        for (auto& it : doc["cartOnlyItems"]) visit(it);
}

// ---------------------------------------------------------------------------
// Project document validation + repair
// ---------------------------------------------------------------------------

// Walk an items array recursively, counting every UUID occurrence.
void count_uuids_in_items(const json& items,
                          std::unordered_map<std::string, int>& counts) {
    if (!items.is_array()) return;
    for (const auto& it : items) {
        if (!it.is_object()) continue;
        const std::string uuid = it.value("uuid", std::string{});
        if (!uuid.empty()) ++counts[uuid];
        if (it.value("type", std::string{}) == "group" && it.contains("children"))
            count_uuids_in_items(it["children"], counts);
    }
}

// Remove duplicate-UUID entries from `items` (keep first occurrence).
// `seen` is the set of already-accepted UUIDs (pre-populated from other arrays
// if needed). Returns the number of items removed.
int remove_duplicate_items(json& items, std::unordered_set<std::string>& seen) {
    if (!items.is_array()) return 0;
    int removed = 0;
    for (int i = static_cast<int>(items.size()) - 1; i >= 0; --i) {
        auto& it = items[i];
        if (!it.is_object()) continue;
        const std::string uuid = it.value("uuid", std::string{});
        if (!uuid.empty()) {
            if (seen.count(uuid)) {
                items.erase(items.begin() + i);
                ++removed;
                continue;
            }
            seen.insert(uuid);
        }
        // Recurse into groups for duplicates within children.
        if (it.value("type", std::string{}) == "group" && it.contains("children"))
            removed += remove_duplicate_items(it["children"], seen);
    }
    return removed;
}

// Inspect `doc` for known corruption patterns. Repairs in place and returns
// a RepairInfo describing what was fixed (empty if nothing needed repair).
// Pre-2.6 items could carry hidden "customActions" (no UI ever created them,
// but the API did): { timePoint, action: { type: play-item | play-index |
// stop-all | http-request } }. They become "time" events (#84); an HTTP target
// becomes a project connection per origin. Pure document transformation.
std::string random_event_id() {
    static std::mutex m;
    static std::mt19937_64 rng{std::random_device{}()};
    std::lock_guard lock{m};
    const auto a = rng(), b = rng();
    char buf[40];
    std::snprintf(buf, sizeof buf, "%08x-%04x-4%03x-%04x-%012llx",
                  static_cast<unsigned>(a >> 32),
                  static_cast<unsigned>((a >> 16) & 0xffff),
                  static_cast<unsigned>(a & 0x0fff),
                  static_cast<unsigned>(0x8000 | ((b >> 48) & 0x3fff)),
                  static_cast<unsigned long long>(b & 0xffffffffffffULL));
    return buf;
}

// The show's event connections, well-formed: string id and plugin (or the
// entry is dropped), a string name ("" when absent or not one), a boolean
// enabled (only absent, null or true enable it, as for events), an object
// config. Every way a connection list arrives goes through this, so the
// clients and the migration below can trust its shape.
// An HTTP connection's "Name: value" header lines with every value hidden:
// what an API token may see of them (an "Authorization: Bearer …" line is a
// password). The names stay, so whoever reads it knows what is set.
// Every header value hidden: what an API token sees (#19).
std::string hide_header_values(const std::string& lines) {
    return secrets::mask_headers(lines, /*all_values=*/true);
}

std::string http_headers_of(const json& c) {
    if (!c.is_object() || c.value("plugin", std::string{}) != "http") return {};
    const auto config = c.find("config");
    if (config == c.end() || !config->is_object()) return {};
    const auto h = config->find("headers");
    return h != config->end() && h->is_string() ? h->get<std::string>() : std::string{};
}

// A preset's own header lines. An HTTP action can carry a password there just
// as its connection can, so a token sees and round-trips them the same way.
std::string preset_headers_of(const json& preset) {
    if (!preset.is_object()) return {};
    const auto options = preset.find("options");
    if (options == preset.end() || !options->is_object()) return {};
    const auto h = options->find("headers");
    return h != options->end() && h->is_string() ? h->get<std::string>() : std::string{};
}

// The show's event connections, well-formed: string id and plugin (or the
// entry is dropped), a string name ("" when absent or not one), a boolean
// enabled (only absent, null or true enable it, as for events), an object
// config. Every way a connection list arrives goes through this, so the
// clients and the migration below can trust its shape. `previous` is what was
// stored before: an HTTP connection's headers that come back exactly as
// redact_event_connections hid them are the stored ones, not new values — a
// token's client saving what it was shown must not wipe the real secret.
json clean_event_connections(const json& connections, const json& previous = json::array()) {
    json clean = json::array();
    if (!connections.is_array()) return clean;
    const auto str = [](const json& c, const char* key) {
        const auto it = c.find(key);
        return it != c.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    for (const auto& c : connections) {
        if (!c.is_object()) continue;
        const std::string id = str(c, "id"), plugin = str(c, "plugin");
        if (id.empty() || plugin.empty()) continue;
        const auto enabled = c.find("enabled");
        json entry{
            {"id", id}, {"plugin", plugin}, {"name", str(c, "name")},
            {"enabled", enabled == c.end() || enabled->is_null() ||
                        (enabled->is_boolean() && enabled->get<bool>())},
            {"config", c.contains("config") && c["config"].is_object() ? c["config"] : json::object()},
        };
        // Serves the Remote pane: its controls may use this connection. Absent
        // rather than false, so a show that doesn't use the pane keeps its shape.
        if (const auto r = c.find("remote"); r != c.end() && r->is_boolean() && r->get<bool>())
            entry["remote"] = true;
        // Reusable action + options (#84). Absent rather than empty when there
        // are none, so a show that doesn't use them keeps its shape.
        if (c.contains("presets") && c["presets"].is_array()) {
            json presets = json::array();
            std::set<std::string> seen;
            for (const auto& p : c["presets"]) {
                if (!p.is_object()) continue;
                const std::string preset_id = str(p, "id"), action = str(p, "action");
                if (preset_id.empty() || action.empty() || !seen.insert(preset_id).second) continue;
                presets.push_back(json{
                    {"id", preset_id}, {"name", str(p, "name")}, {"action", action},
                    {"options", p.contains("options") && p["options"].is_object()
                                    ? p["options"] : json::object()},
                });
            }
            if (!presets.empty()) entry["presets"] = std::move(presets);
        }
        // Every masked value a client sends back is the stored one, line by
        // line: no client is ever sent a secret, so saving what you were shown
        // must not wipe it (F-23). Only while the connection still goes where
        // it went: a mask under a new base URL stays a mask (and asks for a
        // sign-in), or anyone who could edit the address could have the
        // server send the stored credential to a host of their choosing.
        if (plugin == "http" && previous.is_array()) {
            for (const auto& p : previous) {
                if (!p.is_object() || p.value("id", std::string{}) != id) continue;
                if (base_url_of(p) != base_url_of(entry)) break;
                const std::string mine = http_headers_of(entry);
                if (!mine.empty())
                    entry["config"]["headers"] = secrets::restore_headers(mine, http_headers_of(p));
                if (entry.contains("presets") && p.contains("presets") && p["presets"].is_array()) {
                    for (auto& preset : entry["presets"]) {
                        for (const auto& old : p["presets"]) {
                            if (!old.is_object() ||
                                old.value("id", std::string{}) != preset.value("id", std::string{}))
                                continue;
                            const std::string own = preset_headers_of(preset);
                            if (!own.empty())
                                preset["options"]["headers"] =
                                    secrets::restore_headers(own, preset_headers_of(old));
                            break;
                        }
                    }
                }
                break;
            }
        }
        clean.push_back(std::move(entry));
    }
    return clean;
}

// A key binding as clients store it: a non-empty `key` and three modifier
// flags. Null when it isn't one.
json clean_key_binding(const json& b) {
    if (!b.is_object()) return nullptr;
    const auto key = b.find("key");
    if (key == b.end() || !key->is_string()) return nullptr;
    const std::string k = key->get<std::string>();
    if (k.empty() || k.size() > 32) return nullptr;
    const auto flag = [&](const char* name) {
        const auto it = b.find(name);
        return it != b.end() && it->is_boolean() && it->get<bool>();
    };
    return json{{"key", k}, {"ctrlKey", flag("ctrlKey")},
                {"shiftKey", flag("shiftKey")}, {"altKey", flag("altKey")}};
}

std::string binding_combo(const json& b) {
    std::string k = b.value("key", std::string{});
    std::transform(k.begin(), k.end(), k.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return k + (b.value("ctrlKey", false) ? "+c" : "") + (b.value("shiftKey", false) ? "+s" : "") +
           (b.value("altKey", false) ? "+a" : "");
}

// The position keys (cartSlotKeys): position on a page → binding. Positions
// outside a page and malformed bindings are dropped (F-25).
json clean_slot_keys(const json& keys) {
    json out = json::object();
    if (!keys.is_object()) return out;
    for (const auto& [pos, b] : keys.items()) {
        int p = -1;
        if (std::sscanf(pos.c_str(), "%d", &p) != 1 || p < 0 || p >= tabs::kMaxCartsPerPage ||
            std::to_string(p) != pos)
            continue;
        json clean = clean_key_binding(b);
        if (!clean.is_null()) out[pos] = std::move(clean);
    }
    return out;
}

// Keys pinned to one cart (cartPinnedKeys, #74): raw slot → binding. A pin
// belongs to the cart, not to what it plays, so two carts on the same cue
// keep a key each, and a cart that is cleared takes its pin with it (F-13).
// Bindings are checked so a malformed entry can't break every client's key
// handler (F-25), and a key pinned twice keeps its first cart. An RC show
// keyed its pins by item uuid; those move to the slot that holds the item.
json clean_pinned_keys(const json& pins, const json& cart_items) {
    json out = json::object();
    if (!pins.is_object()) return out;
    std::map<int, std::string> bound;   // slot → target
    if (cart_items.is_array()) {
        for (const auto& c : cart_items) {
            if (!c.is_object()) continue;
            const int slot = json_get_or(c, "slot", -1);
            const std::string target = json_get_or(c, "itemUuid", std::string{});
            if (slot >= 0 && !target.empty()) bound.emplace(slot, target);
        }
    }
    std::map<int, json> by_slot;
    for (const auto& [name, b] : pins.items()) {
        json clean = clean_key_binding(b);
        if (clean.is_null()) continue;
        int slot = -1;
        if (std::sscanf(name.c_str(), "%d", &slot) != 1 || std::to_string(slot) != name) {
            slot = -1;
            for (const auto& [s, target] : bound) {
                if (target == name && !by_slot.count(s)) { slot = s; break; }
            }
        }
        if (slot < 0 || slot >= tabs::kCartSlotCount || !bound.count(slot)) continue;
        by_slot.emplace(slot, std::move(clean));
    }
    std::set<std::string> combos;
    for (auto& [slot, b] : by_slot) {
        if (!combos.insert(binding_combo(b)).second) continue;
        out[std::to_string(slot)] = std::move(b);
    }
    return out;
}

// application/x-www-form-urlencoded, as the browser's URLSearchParams wrote
// it for 2.5's desktop-side requests: unreserved characters as they are,
// space as '+', everything else %XX.
std::string form_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : s) {
        if (std::isalnum(c) || c == '*' || c == '-' || c == '.' || c == '_') out += static_cast<char>(c);
        else if (c == ' ') out += '+';
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

// What a pre-2.6 show's customActions become (2.6 moved them to the event
// system). `notes` collects what the operator should hear about: a request
// the new HTTP sender can't make the way the desktop used to.
void migrate_custom_actions(json& doc, std::vector<std::string>* notes = nullptr) {
    const auto uuid_at_index = [&](const json& index) -> std::string {
        if (!index.is_array() || !doc.contains("items")) return {};
        const json* arr = &doc["items"];
        const json* cur = nullptr;
        for (std::size_t d = 0; d < index.size(); ++d) {
            if (!arr->is_array() || !index[d].is_number_integer()) return {};
            const int i = index[d].get<int>();
            if (i < 0 || i >= static_cast<int>(arr->size())) return {};
            cur = &(*arr)[i];
            if (d + 1 < index.size()) {
                if (!cur->contains("children")) return {};
                arr = &(*cur)["children"];
            }
        }
        return cur ? json_get_or(*cur, "uuid", std::string{}) : std::string{};
    };
    const auto http_connection = [&](const std::string& base) -> std::string {
        if (!doc.contains("eventConnections") || !doc["eventConnections"].is_array())
            doc["eventConnections"] = json::array();
        for (const auto& c : doc["eventConnections"])
            if (json_get_or(c, "plugin", std::string{}) == "http" && c.contains("config") &&
                json_get_or(c["config"], "baseUrl", std::string{}) == base)
                return json_get_or(c, "id", std::string{});
        const std::string id = random_event_id();
        doc["eventConnections"].push_back(json{
            {"id", id}, {"name", base}, {"plugin", "http"}, {"enabled", true},
            {"config", {{"baseUrl", base}, {"headers", ""}, {"timeoutMs", 2000}}}});
        return id;
    };
    std::set<std::string> noted_https, noted_local;
    // One customAction → one event, or null when it can't be expressed.
    const auto convert = [&](const json& ca, const json& item) -> json {
        if (!ca.is_object() || !ca.contains("action") || !ca["action"].is_object()) return {};
        const json& a = ca["action"];
        const std::string type = json_get_or(a, "type", std::string{});
        const double time_point = json_get_or(ca, "timePoint", 0.0);
        json ev{{"id", random_event_id()}, {"name", ""}, {"enabled", true},
                {"trigger", "time"}, {"time", time_point},
                {"plugin", "liveplay"}, {"connectionId", nullptr}};
        // 2.5 fired an action at or before the cue's in-point on the first
        // pass; a time marker behind the in-point never does (F-29). Those
        // are start events now. The rest fire once per play, as 2.5's did,
        // not again on every loop.
        if (time_point <= json_get_or(item, "inPoint", 0.0)) {
            ev["trigger"] = "start";
            ev.erase("time");
        } else {
            ev["once"] = true;
        }
        if (type == "play-item" || type == "play-index") {
            const std::string target = type == "play-item"
                ? json_get_or(a, "uuid", std::string{})
                : uuid_at_index(a.contains("index") ? a["index"] : json{});
            if (target.empty()) return {};
            ev["action"]  = "play-item";
            ev["options"] = {{"item", target}};
            return ev;
        }
        if (type == "stop-all") {
            // 2.5's stopped each cue over its own Stop fade (or at once), not
            // over the Stop All fade.
            ev["action"]  = "stop-all";
            ev["options"] = {{"stopFade", "cue"}};
            return ev;
        }
        if (type != "http-request" || !a.contains("request") || !a["request"].is_object())
            return {};
        const json& r = a["request"];
        const std::string url = json_get_or(r, "url", std::string{});
        // origin = scheme://host[:port]; the rest is the path.
        const auto scheme_end = url.find("://");
        const auto path_start = url.find('/', scheme_end == std::string::npos ? 0 : scheme_end + 3);
        const std::string base = url.substr(0, path_start);
        const std::string path = path_start == std::string::npos ? std::string{"/"}
                                                                 : url.substr(path_start);
        if (base.empty()) return {};
        // F-28: 2.5 sent JSON only when it said "json"; anything else, or
        // nothing, was a form, URL-encoded.
        const bool json_body = json_get_or(r, "contentType", std::string{}) == "json";
        std::string body;
        if (r.contains("body") && r["body"].is_object() && !r["body"].empty()) {
            if (json_body) {
                body = r["body"].dump();
            } else {
                for (const auto& [k, v] : r["body"].items()) {
                    if (!body.empty()) body += '&';
                    body += form_encode(k) + "=" +
                            form_encode(v.is_string() ? v.get<std::string>() : v.dump());
                }
            }
        }
        if (notes) {
            std::string lower = base;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (lower.rfind("https://", 0) == 0 && noted_https.insert(base).second) {
                notes->push_back("An HTTP action to " + base + " became an event, but LivePlay "
                                 "can't send HTTPS requests yet, so it will fail until that "
                                 "address takes http://.");
            }
            const auto host_start = lower.find("://");
            const std::string host = lower.substr(host_start == std::string::npos ? 0 : host_start + 3);
            if ((host.rfind("localhost", 0) == 0 || host.rfind("127.", 0) == 0) &&
                noted_local.insert(base).second) {
                notes->push_back("An HTTP action to " + base + " became an event. Events are "
                                 "sent by the LivePlay server, so on a remote server that "
                                 "address means the server's machine, not this one.");
            }
        }
        ev["plugin"]       = "http";
        ev["action"]       = "request";
        ev["connectionId"] = http_connection(base);
        ev["options"] = {
            {"method", json_get_or(r, "method", std::string{"GET"})},
            {"path", path}, {"headers", ""},
            {"contentType", body.empty() ? "none"
                            : json_body  ? "application/json"
                                         : "application/x-www-form-urlencoded"},
            {"body", body}};
        return ev;
    };

    const std::function<void(json&)> visit = [&](json& arr) {
        if (!arr.is_array()) return;
        for (auto& item : arr) {
            if (!item.is_object()) continue;
            if (item.contains("children")) visit(item["children"]);
            if (!item.contains("customActions")) continue;
            json evs = item.contains("events") && item["events"].is_array()
                           ? item["events"] : json::array();
            if (item["customActions"].is_array())
                for (const auto& ca : item["customActions"]) {
                    json ev = convert(ca, item);
                    if (ev.is_object()) evs.push_back(std::move(ev));
                }
            if (!evs.empty()) item["events"] = std::move(evs);
            item.erase("customActions");
        }
    };
    if (doc.contains("items")) visit(doc["items"]);
    if (doc.contains("cartOnlyItems")) visit(doc["cartOnlyItems"]);
}

// "major.minor" of a document's `version`, or 0.0 when it has none.
std::pair<int, int> document_version_of(const json& doc) {
    const std::string v = json_get_or(doc, "version", std::string{});
    int major = 0, minor = 0;
    if (std::sscanf(v.c_str(), "%d.%d", &major, &minor) < 1) return {0, 0};
    return {major, minor};
}

// True when `doc` already uses something only 2.6 writes: tabs, pages,
// connections, pinned cart keys, or a cue's events, automation or tab. A 2.6
// pre-release (RC1 and earlier dev builds) still stamped "2.0.0", and its
// shows must not be treated as 2.5 (R2-11).
bool document_uses_2_6(const json& doc) {
    if (!doc.is_object()) return false;
    // Something, not an empty placeholder: a script may send "events": [].
    const auto has = [](const json& o, const char* key) {
        const auto it = o.find(key);
        if (it == o.end() || it->is_null()) return false;
        if (it->is_array() || it->is_object()) return !it->empty();
        if (it->is_string()) return !it->get<std::string>().empty();
        return true;
    };
    for (const char* key : {"playlistTabs", "cartPages", "eventConnections", "cartPinnedKeys", "showId"})
        if (has(doc, key)) return true;
    bool found = false;
    std::function<void(const json&)> visit = [&](const json& arr) {
        if (!arr.is_array() || found) return;
        for (const auto& it : arr) {
            if (!it.is_object()) continue;
            if (has(it, "events") || has(it, "volumeAutomation") || has(it, "tabId")) {
                found = true;
                return;
            }
            if (it.contains("children")) visit(it["children"]);
        }
    };
    if (doc.contains("items")) visit(doc["items"]);
    if (!found && doc.contains("cartOnlyItems")) visit(doc["cartOnlyItems"]);
    return found;
}

// A show saved by LivePlay before 2.6 says so: every one of them carries a
// "version" ("2.0.0"). A document with none was made by hand or by a script
// against the API, and gets today's behaviour; so does one that already uses
// 2.6 features whatever its version says.
bool document_predates_2_6(const json& doc) {
    if (json_get_or(doc, "version", std::string{}).empty()) return false;
    if (document_uses_2_6(doc)) return false;
    return document_version_of(doc) < std::make_pair(2, 6);
}

// 2.5 and earlier stored duckFadeIn / duckFadeOut (new cues got 0.25 s and
// 1 s) but never used them: every duck and its release took 50 ms. 2.6 honours
// them (#78), which would have slowed every existing duck. A show from before
// 2.6 keeps the timing it had (F-07); a show made in 2.6 gets the new one.
// Cues whose stored times this changes are reported to the operator.
void migrate_legacy_duck_times(json& doc, std::vector<std::string>* notes = nullptr) {
    if (!document_predates_2_6(doc)) return;
    const double legacy = static_cast<double>(audio::PlaybackItem::kDefaultGainRamp.count()) / 1000.0;
    int changed = 0;
    const std::function<void(json&)> visit = [&](json& arr) {
        if (!arr.is_array()) return;
        for (auto& item : arr) {
            if (!item.is_object()) continue;
            if (item.contains("children")) visit(item["children"]);
            auto dk = item.find("duckingBehavior");
            if (dk == item.end() || !dk->is_object()) continue;
            const bool ducks = json_get_or(*dk, "mode", std::string{}) == "duck-others";
            const auto differs = [&](const char* key) {
                const auto v = dk->find(key);
                return v != dk->end() && v->is_number() && std::abs(v->get<double>() - legacy) > 1e-9;
            };
            if (ducks && (differs("duckFadeIn") || differs("duckFadeOut"))) ++changed;
            (*dk)["duckFadeIn"]  = legacy;
            (*dk)["duckFadeOut"] = legacy;
        }
    };
    if (doc.contains("items")) visit(doc["items"]);
    if (doc.contains("cartOnlyItems")) visit(doc["cartOnlyItems"]);
    if (changed && notes)
        notes->push_back(std::to_string(changed) + " ducking cue(s) keep the 50 ms dip and return "
                         "they always had; set their times in the cue's Ducking settings to change it");
}

// A show from before 2.6 with no pages has the one implicit page of 16 carts.
// 2.5 let the API bind slots up to 63, and those fired; a page of 16 would
// hide them (R2-10). Such a show gets a first page big enough to show every
// binding it has, so its control-surface buttons keep working.
void migrate_legacy_cart_page(json& doc) {
    if (!doc.is_object() || doc.contains("cartPages") || !document_predates_2_6(doc)) return;
    int max_slot = -1;
    if (doc.contains("cartItems") && doc["cartItems"].is_array())
        for (const auto& c : doc["cartItems"])
            if (c.is_object() && c.contains("slot") && c["slot"].is_number_integer())
                max_slot = std::max(max_slot, c["slot"].get<int>());
    if (max_slot < tabs::kDefaultCartsPerPage || max_slot >= tabs::kCartSlotsPerPage) return;
    const int size = std::clamp(((max_slot + 1 + 3) / 4) * 4, tabs::kDefaultCartsPerPage,
                                tabs::kMaxCartsPerPage);
    doc["cartPages"] = json::array({json{{"id", "default"}, {"name", ""},
                                         {"size", size}, {"slotBase", 0}}});
}

// Every format upgrade a document gets on its way in, then the version that
// says it has had them, so a show is upgraded once (F-08). The version is
// what tells a later LivePlay that this show uses 2.6's tabs, pages and
// events. Returns notes for the operator.
std::vector<std::string> upgrade_document(json& doc) {
    std::vector<std::string> notes;
    // Pages first: tabs::normalise would otherwise see none and keep none.
    migrate_legacy_cart_page(doc);
    tabs::normalise(doc);
    migrate_legacy_duck_times(doc, &notes);
    // Last of the "is this from before 2.6?" questions: the actions migration
    // adds events and connections, which say "2.6".
    migrate_custom_actions(doc, &notes);
    // Every show is known by an id of its own (R2-12), not by where it is.
    if (doc.is_object() && json_get_or(doc, "showId", std::string{}).empty())
        doc["showId"] = random_event_id();
    if (doc.contains("cartSlotKeys")) doc["cartSlotKeys"] = clean_slot_keys(doc["cartSlotKeys"]);
    if (doc.contains("cartPinnedKeys"))
        doc["cartPinnedKeys"] = clean_pinned_keys(doc["cartPinnedKeys"],
                                                  doc.value("cartItems", json::array()));
    if (doc.is_object() && document_version_of(doc) < std::make_pair(2, 6))
        doc["version"] = kDocumentVersion;
    return notes;
}

RepairInfo detect_and_repair(json& doc) {
    RepairInfo info;

    // Not repairs, so not reported as such: tidying, and a format upgrade.
    // What the upgrade couldn't carry over exactly is reported.
    if (doc.contains("eventConnections"))
        doc["eventConnections"] = clean_event_connections(doc["eventConnections"]);
    if (doc.contains("remote")) doc["remote"] = remote::clean(doc["remote"]);
    for (auto& note : upgrade_document(doc)) {
        info.repaired = true;
        info.issues.push_back(std::move(note));
    }

    // ---- 1. lastModified stored as Unix integer instead of ISO string ----
    if (doc.contains("lastModified") && !doc["lastModified"].is_string()) {
        doc["lastModified"] = read_last_modified(doc);
        info.repaired = true;
        info.issues.push_back(
            "lastModified was stored as a number; converted to ISO 8601 string");
    }

    // ---- 2. Duplicate UUIDs in the items array ----
    if (doc.contains("items") && doc["items"].is_array()) {
        std::unordered_set<std::string> seen;
        const int removed = remove_duplicate_items(doc["items"], seen);
        if (removed > 0) {
            info.repaired = true;
            info.issues.push_back(
                "Removed " + std::to_string(removed) +
                " duplicate item(s) from the playlist");
        }
    }

    // ---- 3. Duplicate UUIDs in cartOnlyItems ----
    if (doc.contains("cartOnlyItems") && doc["cartOnlyItems"].is_array()) {
        // Build the already-seen set from items so cross-array dupes are caught.
        std::unordered_set<std::string> seen;
        if (doc.contains("items")) {
            std::unordered_map<std::string, int> counts;
            count_uuids_in_items(doc["items"], counts);
            for (auto& [u, _] : counts) seen.insert(u);
        }
        const int removed = remove_duplicate_items(doc["cartOnlyItems"], seen);
        if (removed > 0) {
            info.repaired = true;
            info.issues.push_back(
                "Removed " + std::to_string(removed) +
                " duplicate item(s) from the cart");
        }
    }

    return info;
}

// ---------------------------------------------------------------------------
// Output Target loudness standards.
// The server is the single authority on these numbers. The client reads them
// back through settings["outputTargetLevels"] embedded in every full_document()
// / header_document() response and in the settings_patched broadcast.
// ---------------------------------------------------------------------------
struct OutputTargetLevels {
    float blue_below;            // meter reads blue below this value
    float green_min;             // green zone start
    float green_max;             // green zone end
    float yellow_min;            // yellow zone start (== green_max)
    float yellow_max;            // yellow zone end (== red threshold == hard limit)
    float limiter_ceiling_db;    // brickwall limiter ceiling for this platform
    float auto_volume_target_db; // target for the auto-volume normalise feature
    const char* meter_unit;      // preferred unit: "LUFS" | "dBFS" | "dBTP" | "RMS"
    const char* waveform_color;  // CSS hex color for the properties-panel waveform
};

// All zone boundaries are in the same unit as meter_unit for that platform.
static const std::unordered_map<std::string, OutputTargetLevels> kOutputTargets {
    // EBU R128 — integrated loudness target -23 LUFS, max TP -1 dBTP
    {"ebu-r128",  {-28.0f, -28.0f, -20.0f, -20.0f, -1.0f,  -1.0f,  -23.0f, "LUFS", "#00e676"}},
    // Streaming (Spotify, Apple Music, YouTube) — target ~ -14 LUFS
    {"streaming", {-19.0f, -19.0f, -11.0f, -11.0f, -1.0f,  -1.0f,  -14.0f, "LUFS", "#00e676"}},
    // Radio broadcast (EBU R128 S1 / ITU BS.1770-4 radio) — target -16 LUFS
    {"radio",     {-21.0f, -21.0f, -13.0f, -13.0f, -1.0f,  -1.0f,  -16.0f, "LUFS", "#00e676"}},
    // Netflix (OAPP — Operational Audio Practice for Post) — -27 LUFS, TP -2 dBTP
    {"netflix",   {-32.0f, -32.0f, -24.0f, -24.0f, -2.0f,  -2.0f,  -27.0f, "LUFS", "#00e676"}},
    // Live / Digital Console — dBFS peaks, green comfort at -9 dBFS peak (-18 RMS)
    {"live",      {-24.0f, -24.0f, -9.0f,  -9.0f,  -0.1f,  -0.1f,  -18.0f, "dBFS", "#00e676"}},
};

static json compute_output_target_levels(const json& settings) {
    const std::string target = settings.value("outputTarget", std::string{"ebu-r128"});
    auto it = kOutputTargets.find(target);
    if (it == kOutputTargets.end()) it = kOutputTargets.find("ebu-r128");
    const auto& lv = it->second;
    return json{
        {"blueBelow",          lv.blue_below},
        {"greenMin",           lv.green_min},
        {"greenMax",           lv.green_max},
        {"yellowMin",          lv.yellow_min},
        {"yellowMax",          lv.yellow_max},
        {"redAbove",           lv.yellow_max},
        {"limiterCeilingDb",   lv.limiter_ceiling_db},
        {"autoVolumeTargetDb", lv.auto_volume_target_db},
        {"meterUnit",          lv.meter_unit},
        {"waveformColor",      lv.waveform_color},
    };
}

// Resolve the project's meter ballistics from settings.meterBallistics
// (preset id) / settings.meterBallisticsCustom ({attackMs, releaseMs,
// rmsWindowMs}, used when the preset id is "custom"). Unknown or absent
// values fall back to the engine default (digital-ppm feel).
static audio::MeterBallistics meter_ballistics_from_settings(const json& settings) {
    const std::string preset =
        settings.value("meterBallistics", std::string{"digital-ppm"});
    if (preset == "custom" &&
        settings.contains("meterBallisticsCustom") &&
        settings["meterBallisticsCustom"].is_object()) {
        const auto& c = settings["meterBallisticsCustom"];
        audio::MeterBallistics b;
        b.attack_ms     = std::clamp(c.value("attackMs",    1.0f),   0.0f, 5000.0f);
        b.release_ms    = std::clamp(c.value("releaseMs",   300.0f), 0.0f, 10000.0f);
        b.rms_window_ms = std::clamp(c.value("rmsWindowMs", 300.0f), 1.0f, 10000.0f);
        return b;
    }
    return audio::meter_ballistics_from_preset(preset)
        .value_or(audio::MeterBallistics{});
}

// The unit this PROJECT implies, which since U4 is the only thing the document
// still has to say about metering: settings.meterMode moved to the person, so
// what is left is the output target's recommended unit. A show mastered for
// EBU R128 still wants loudness computed even when nobody has opened a meter,
// because the limiter ceiling and the target levels are the show's, and an
// operator who has expressed no preference should see the unit the show is
// being made in. Mirrors the client's useOutputTarget fallback.
static std::string project_meter_mode(const json& settings) {
    return compute_output_target_levels(settings)
        .value("meterUnit", std::string{"LUFS"});
}

// ---------------------------------------------------------------------------
// The settings registry
// ---------------------------------------------------------------------------
// Every key `document_["settings"]` may carry, with the type and range that
// make it valid. Before this table existed, patch_settings() looped over the
// incoming patch and wrote each key straight into the show document, so any
// client could persist any key of any type into a .liveplay and only a
// handful of them had server meaning. The document is the portable artifact —
// it should not be an open bag.
//
// Unknown keys are DROPPED, not rejected, and that is deliberate. The client
// watches its whole settings object and PATCHes all of it back whenever any
// part changes (useProject.ts), and the object it holds is the one
// full_document() decorated with the derived outputTargetLevels. Answering a
// stray key with 400 would therefore fail every settings edit in the app.
// Dropping buys the guarantee that actually matters — the document only ever
// contains registered keys — without breaking that round trip.
//
// Numbers clamp rather than drop, matching merge_bus_dsp()'s convention for
// every other client-supplied number in this file.
enum class SettingKind {
    Bool,
    Enum,          // string, one of `allowed`
    Number,        // double, clamped to [min, max]
    Integer,       // whole number, clamped to [min, max]
    StringOrNull,  // free string, or null to clear
    Ballistics,    // the meterBallisticsCustom object
    Derived,       // computed server-side; never accepted from a client
    Relocated,     // moved to a user profile (U4); read on load, never stored
};

struct SettingSpec {
    SettingKind                   kind;
    double                        min = 0.0;
    double                        max = 0.0;
    std::vector<std::string_view> allowed{};
};

// Function-local static: avoids any static-init-order dependency on
// kOutputTargets, which shares this translation unit.
static const std::unordered_map<std::string, SettingSpec>& settings_registry() {
    static const std::unordered_map<std::string, SettingSpec> kRegistry = {
        // --- Audio / metering -------------------------------------------
        // Where this show's timecode goes, as a LOGICAL output name — the
        // same vocabulary a bus uses, bound to hardware by the machine's
        // output map (D38). It replaced ltcDevice, which named a sound card
        // in a document meant to travel.
        {"ltcOutput",                     {SettingKind::StringOrNull}},
        {"outputTarget",                  {SettingKind::Enum, 0, 0,
                                           {"ebu-r128", "streaming", "radio", "netflix", "live"}}},
        {"meterBallistics",               {SettingKind::Enum, 0, 0,
                                           {"digital-ppm", "ppm-i", "ppm-ii", "vu", "instant",
                                            "custom"}}},
        {"meterBallisticsCustom",         {SettingKind::Ballistics}},
        {"disableLimiter",                {SettingKind::Bool}},

        // --- Playback ----------------------------------------------------
        {"defaultTransitionMode",         {SettingKind::Enum, 0, 0,
                                           {"crossfade", "start-next"}}},
        // With two or more cues on air and no Up Next armed, which one GO
        // and Up Next continue from: the one fired first (absent; 2.5 and
        // the desktop always did) or the one fired last (R2-08).
        {"goContinuesFrom",               {SettingKind::Enum, 0, 0,
                                           {"earliest", "latest"}}},
        {"autoCueNextWithoutEndBehavior", {SettingKind::Bool}},
        // 60 s is well past any musical fade and still finite, so a typo'd
        // value cannot wedge Stop-All into an unstoppable ramp.
        {"stopAllFadeMs",                 {SettingKind::Integer, 0.0, 60'000.0}},
        // Absent = true: Stop All is a panic button and silences the preview
        // audition too. False lets an operator keep pre-listening through a
        // stop-all (#60).
        {"stopAllStopsPreview",           {SettingKind::Bool}},
        // Absent = false: the cues Stop All stops fire no end events. True
        // fires them (they still can't start a cue). A panic never does.
        {"stopAllFiresEvents",            {SettingKind::Bool}},
        // Absent = false: Stop All (and a cue in "stop all others" ducking
        // mode) fades every cue over one time. True: each cue over its own
        // Stop button fade (#85). A panic is always a cut.
        {"stopAllUsesItemFade",           {SettingKind::Bool}},
        {"disableAutoVolumeAndTrim",      {SettingKind::Bool}},
        {"disableSilenceWarning",         {SettingKind::Bool}},

        // --- UI / project ------------------------------------------------
        {"autoSave",                      {SettingKind::Bool}},
        // Matches normalizeIndexDisplayStart() on the client: a non-negative
        // whole number. The ceiling is arbitrary but keeps the displayed cue
        // number inside a sane column width.
        {"indexDisplayStart",             {SettingKind::Integer, 0.0, 1'000'000.0}},

        // --- Legacy, still honoured on the way in ------------------------
        // All three migrate at load and are erased from the document there —
        // the first two onto buses, ltcDevice onto ltcOutput. They stay
        // registered so a pre-2.5 client patching one is handled by the
        // migration rather than silently dropped; patch_settings() rewrites
        // ltcDevice to ltcOutput on the way in, so the live key keeps exactly
        // one writer.
        {"defaultOutputDevice",           {SettingKind::StringOrNull}},
        {"previewDevice",                 {SettingKind::StringOrNull}},
        {"ltcDevice",                     {SettingKind::StringOrNull}},

        // --- Relocated to the person (U4) ---------------------------------
        // These two belong to whoever is looking at the screen, not to the
        // show: which unit a meter is drawn in, and whether the playlist
        // chases the playing cue. They live in a user profile now
        // (user_prefs.hpp). Registered rather than deleted so the drop is
        // explained instead of reading as "not a known setting" — a 2.4
        // document still carries them, and a 2.4 client still patches them.
        {"meterMode",                     {SettingKind::Relocated}},
        {"uiScrollToPlaying",             {SettingKind::Relocated}},

        // --- Derived ------------------------------------------------------
        // compute_output_target_levels() owns this. full_document() injects a
        // fresh copy on every read, so the client always has it and hands it
        // straight back; accepting it is what used to persist a stale copy
        // into the saved document.
        {"outputTargetLevels",            {SettingKind::Derived}},
    };
    return kRegistry;
}

// Validate one key against the registry. Returns the value to persist, or
// nullopt to drop it — with `why` describing the reason for the log line.
static std::optional<json> validate_setting(const std::string& key,
                                            const json&        value,
                                            std::string&       why) {
    const auto& reg = settings_registry();
    const auto  it  = reg.find(key);
    if (it == reg.end()) {
        why = "not a known setting";
        return std::nullopt;
    }
    const SettingSpec& spec = it->second;

    switch (spec.kind) {
    case SettingKind::Derived:
        why = "computed server-side";
        return std::nullopt;

    case SettingKind::Relocated:
        why = "moved to user preferences — PATCH /api/prefs";
        return std::nullopt;

    // Every accepted branch wraps the value explicitly: nlohmann's greedy
    // converting constructor means `return value;` for an lvalue json does not
    // resolve to optional<json>.
    case SettingKind::Bool:
        if (!value.is_boolean()) { why = "expected a boolean"; return std::nullopt; }
        return std::optional<json>{value};

    case SettingKind::StringOrNull:
        if (value.is_null() || value.is_string()) return std::optional<json>{value};
        why = "expected a string or null";
        return std::nullopt;

    case SettingKind::Enum: {
        if (!value.is_string()) { why = "expected a string"; return std::nullopt; }
        const auto s = value.get<std::string>();
        for (const auto& a : spec.allowed)
            if (s == a) return std::optional<json>{value};
        why = "not one of the accepted values";
        return std::nullopt;
    }

    case SettingKind::Number: {
        if (!value.is_number()) { why = "expected a number"; return std::nullopt; }
        return std::optional<json>{json(std::clamp(value.get<double>(), spec.min, spec.max))};
    }

    case SettingKind::Integer: {
        if (!value.is_number()) { why = "expected a number"; return std::nullopt; }
        const double c = std::clamp(value.get<double>(), spec.min, spec.max);
        return std::optional<json>{json(static_cast<long long>(std::trunc(c)))};
    }

    case SettingKind::Ballistics: {
        if (!value.is_object()) { why = "expected an object"; return std::nullopt; }
        // Same clamps meter_ballistics_from_settings() applies when reading,
        // hoisted to the write so the stored value and the applied value
        // cannot disagree. Unrecognised sub-keys are dropped with the rest.
        json out = json::object();
        out["attackMs"]    = std::clamp(value.value("attackMs",    1.0),   0.0, 5'000.0);
        out["releaseMs"]   = std::clamp(value.value("releaseMs",   300.0), 0.0, 10'000.0);
        out["rmsWindowMs"] = std::clamp(value.value("rmsWindowMs", 300.0), 1.0, 10'000.0);
        return std::optional<json>{std::move(out)};
    }
    }
    why = "unhandled setting kind";
    return std::nullopt;
}

} // namespace

// ADL-visible to_json overloads — must be in liveplay::core (not anonymous namespace)
// so nlohmann's adl_serializer can find them for push_back / operator= conversions.
void to_json(json& j, const CueMeta& m) {
    j = json{
        {"id",                 m.id.value},
        {"display_name",       m.display_name},
        {"file_path",          util::path_to_utf8(m.file_path)},
        {"artist",             m.artist},
        {"title",              m.title},
        {"duration_sec",       m.duration_seconds},
        {"gain_db",            m.gain_db},
        {"fade_in_ms",         m.fade_in_ms.count()},
        {"fade_out_ms",        m.fade_out_ms.count()},
        {"ltc_enabled",        m.ltc_enabled},
        {"ltc_fps",            m.ltc_frame_rate_index},
        {"ltc_offset_ns",      static_cast<long long>(m.ltc_offset_ns.count())},
        {"ltc_start_timecode", m.ltc_start_timecode},
    };
}

void to_json(json& j, const MixerChannelMeta& m) {
    j = json{
        {"id",           m.id.value},
        {"display_name", m.display_name},
        {"gain_db",      m.gain_db},
        {"muted",        m.muted},
        {"pfl",          m.pfl},
    };
}

void to_json(json& j, const RouteSendV2& r) {
    j = json{
        {"source_channel",    r.source_channel},
        {"destination_mixer", r.destination_mixer.value},
        {"gain_db",           r.gain_db},
        {"lane",              r.lane},
    };
}

void to_json(json& j, const MixerToMasterV2& r) {
    j = json{
        {"mixer",           r.mixer.value},
        {"master_channel",  r.master_channel},
        {"gain_db",         r.gain_db},
        {"lane",            r.lane},
    };
}

void to_json(json& j, const MasterAssignment& a) {
    j = json{
        {"master_channel", a.master_channel},
        {"device",         a.device.value},
        {"hw_channel",     a.hw_channel},
    };
}

namespace {
audio::LTCFrameRate fps_index_to_rate(int idx) noexcept {
    switch (idx) {
        case 0: return audio::LTCFrameRate::Fps24;
        case 1: return audio::LTCFrameRate::Fps25;
        case 2: return audio::LTCFrameRate::Fps2997_NDF;
        case 3: return audio::LTCFrameRate::Fps2997_DF;
        default: return audio::LTCFrameRate::Fps30;
    }
}

// Convert a "HH:MM:SS:FF" (or "HH:MM:SS;FF" drop-frame) SMPTE string and a
// frame-rate index into a nanosecond offset suitable for LTCGenerator::configure().
// The offset is the timecode value at playhead position zero.
std::chrono::nanoseconds parse_smpte_timecode_to_ns(const std::string& tc,
                                                     int fps_index) noexcept {
    // Integer fps used for frame counting; real fps used for time conversion.
    static constexpr int    kFpsInt[]  = {24, 25, 30, 30, 30};
    static constexpr double kFpsReal[] = {24.0, 25.0,
                                          30000.0 / 1001.0,   // 29.97 NDF
                                          30000.0 / 1001.0,   // 29.97 DF
                                          30.0};
    const int   idx     = std::clamp(fps_index, 0, 4);
    const int   fps_int = kFpsInt[idx];
    const double fps    = kFpsReal[idx];

    int hh = 0, mm = 0, ss = 0, ff = 0;
    // Try both ':' separator (NDF) and ';' separator (DF convention).
    if (std::sscanf(tc.c_str(), "%d:%d:%d:%d", &hh, &mm, &ss, &ff) < 4)
        std::sscanf(tc.c_str(), "%d:%d:%d;%d", &hh, &mm, &ss, &ff);

    hh = std::clamp(hh, 0, 23);
    mm = std::clamp(mm, 0, 59);
    ss = std::clamp(ss, 0, 59);
    ff = std::clamp(ff, 0, fps_int - 1);

    const long long total_frames =
        static_cast<long long>(hh) * 3600LL * fps_int +
        static_cast<long long>(mm) *   60LL * fps_int +
        static_cast<long long>(ss)           * fps_int +
        static_cast<long long>(ff);

    const double seconds = static_cast<double>(total_frames) / fps;
    return std::chrono::nanoseconds{static_cast<long long>(seconds * 1e9)};
}

} // namespace

// ---------------------------------------------------------------------------

namespace {
// events::Host for the built-in plugins: the operator's verbs, nothing more.
class EventHost final : public events::Host {
public:
    explicit EventHost(ProjectState& state) : state_(state) {}
    bool play_item(const std::string& uuid) override { return state_.trigger_item(uuid); }
    bool stop_item(const std::string& uuid) override { return state_.stop_item(uuid); }
    void stop_all(bool cue_fades) override {
        if (cue_fades) state_.stop_all_cues(std::nullopt, false, /*own_fades=*/true);
        else           state_.stop_all_cues();
    }
    bool pause_item(const std::string& uuid) override { return state_.pause_item(uuid); }
    bool resume_item(const std::string& uuid) override { return state_.resume_item(uuid); }
    bool arm_next(const std::string& uuid) override {
        state_.set_next_item_override(uuid, /*manual=*/true);
        return true;
    }
    std::optional<double> cue_offset_db(const std::string& uuid) override {
        return state_.cue_level_offset_db(uuid);
    }
    bool set_cue_offset_db(const std::string& uuid, double db) override {
        return state_.set_cue_level_offset_db(uuid, db);
    }
    json buses() override { return state_.buses_document(); }
    std::vector<std::string> outputs() override { return state_.output_names(); }
    bool set_bus_live(const std::string& id, const json& patch) override {
        bool ok = true;
        if (patch.contains("gainDb")) ok &= state_.set_bus_gain_live(id, patch.value("gainDb", 0.0f));
        if (patch.contains("pan"))    ok &= state_.set_bus_pan_live(id, patch.value("pan", 0.0f));
        if (patch.contains("dsp"))    ok &= state_.set_bus_dsp_live(id, patch["dsp"]);
        if (patch.contains("send") && patch["send"].is_object())
            ok &= state_.set_bus_send_live(id, patch["send"].value("id", std::string{}),
                                           patch["send"].value("levelDb", 0.0f));
        return ok;
    }
    std::string patch_bus(const std::string& id, const json& patch) override {
        using PR = ProjectState::PatchBusResult;
        const PR r = state_.patch_bus_from_event(id, patch);
        if (r == PR::Ok) {
            state_.notify_clients(json{{"type", "doc_patch"}, {"op", "buses_patched"},
                                       {"buses", state_.buses_document()}});
            return {};
        }
        switch (r) {
            case PR::NotFound:      return "no such bus";
            case PR::Cycle:
            case PR::SendCycle:     return "that would route the bus into itself";
            case PR::UnknownTarget:
            case PR::SendUnknownTarget: return "no such destination";
            case PR::IllegalTarget:
            case PR::SendIllegalTarget: return "nothing may feed the preview bus";
            case PR::RefusedMasterToBus: return "the master bus goes to an output, not another bus";
            case PR::RefusedPreviewToBus:
            case PR::RefusedPreviewSend: return "the preview bus may only go to an output";
            default:                return "the mixer refused the change";
        }
    }
    bool stops_use_item_fade() override {
        const json doc = state_.full_document();
        const auto st = doc.find("settings");
        return st != doc.end() && st->is_object() &&
               json_get_or(*st, "stopAllUsesItemFade", false);
    }
    void set_stops_use_item_fade(bool on) override {
        // Live, not saved: the show keeps the operator's setting (F-22).
        state_.patch_settings(json{{"stopAllUsesItemFade", on}}, nullptr, /*from_event=*/true);
        // Every client's Settings > Playback follows, as for a PATCH.
        json frame = json::object();
        frame["type"]     = "doc_patch";
        frame["op"]       = "settings_patched";
        frame["settings"] = state_.full_document()["settings"];
        state_.notify_clients(frame);
    }
    double master_gain_db() override { return state_.master_gain_db(); }
    void set_master_gain_db(double db, bool final) override {
        state_.set_master_gain_db(static_cast<float>(db), final);
    }
private:
    ProjectState& state_;
};
} // namespace

ProjectState::ProjectState(audio::AudioEngine& engine, OutputMap& outputs)
    : engine_(engine), outputs_(outputs) {
    {
        std::lock_guard lock{mutex_};
        document_ = default_empty_document();
        // A server with no project open still has a desk: the default master
        // and preview buses (D35), so /api/buses and the mixer never look at
        // an empty rail and the house pair is wired from the start.
        load_buses_locked();
        write_buses_to_document_locked();
        pending_bus_migration_ = {};
    }
    materialise_buses();

    // Event system (#84): built before the sequencer, which feeds it.
    event_host_ = std::make_unique<EventHost>(*this);
    events_ = std::make_unique<events::Dispatcher>();
    for (const auto make : events::builtin_plugins())
        events_->add_plugin(make(*event_host_));
    // The Remote pane's level kinds, once (see level_kinds_).
    for (const auto& schema : events_->plugins_json()) {
        if (!schema.is_object() || !schema.contains("levels") || !schema["levels"].is_array()) continue;
        auto& kinds = level_kinds_[schema.value("id", std::string{})];
        for (const auto& l : schema["levels"])
            if (l.is_object() && l.contains("id") && l["id"].is_string())
                kinds[l["id"].get<std::string>()] = {l.value("feedback", false),
                                                     l.value("maxFrom", std::string{})};
    }
    remote_levels_ = std::make_unique<RemoteLevels>(
        [this](const std::string& id, std::string& why) -> std::optional<RemoteLevels::Ref> {
            std::lock_guard lock{mutex_};
            const json layout = remote::clean(document_.value("remote", json::object()));
            const json* control = remote::find_control(layout, id);
            if (!control) { why = "no such control"; return std::nullopt; }
            return remote_level_ref_locked(*control, why);
        },
        [this] {
            std::vector<RemoteLevels::Ref> out;
            std::lock_guard lock{mutex_};
            const json layout = remote::clean(document_.value("remote", json::object()));
            for (const auto& c : layout["controls"]) {
                if (c.value("kind", std::string{}) != "level") continue;
                std::string why;
                if (auto ref = remote_level_ref_locked(c, why)) out.push_back(std::move(*ref));
            }
            return out;
        });
    events_->set_result_callback([this](const events::Job& job, const events::Result& r) {
        std::function<void(const json&)> cb, conns_cb;
        json conns;
        {
            std::lock_guard lock{mutex_};
            cb = event_fired_broadcaster_;
            // A device that refuses the credentials asks for a sign-in; one
            // that takes them again clears it (F-23).
            if (!job.connection_id.empty()) {
                const auto it = connection_auth_.find(job.connection_id);
                bool changed = false;
                if (!r.ok && !r.auth.empty() &&
                    (it == connection_auth_.end() || it->second != r.auth)) {
                    connection_auth_[job.connection_id] = r.auth;
                    changed = true;
                } else if (r.ok && it != connection_auth_.end() && it->second == "rejected") {
                    connection_auth_.erase(it);
                    changed = true;
                }
                if (changed) {
                    conns_cb = connections_broadcaster_;
                    conns    = connections_with_auth_locked();
                }
            }
        }
        if (conns_cb) conns_cb(conns);
        if (!cb) return;
        json msg{{"itemUuid", job.ctx.item_uuid}, {"eventId", job.ctx.event_id},
                 {"trigger", job.ctx.trigger}, {"plugin", job.plugin},
                 {"action", job.action}, {"ok", r.ok}};
        if (!r.ok) msg["error"] = r.error;
        if (!r.auth.empty()) msg["auth"] = r.auth;
        if (!job.connection_id.empty()) msg["connectionId"] = job.connection_id;
        cb(msg);
    });

    start_sequencer();
    // Background decoder for single-item adds/media swaps (#43).
    loader_thread_ = std::thread([this] { loader_loop(); });
}

void ProjectState::stop_background_work() {
    stop_sequencer();
    // Its threads call the plugins, so it goes before they are stopped.
    if (remote_levels_) remote_levels_->stop();
    // After the sequencer (its only scheduler), before anything an event's
    // plugin could call into (the LivePlay plugin plays and stops cues).
    if (events_) events_->stop();
    stop_loaders();
    // Make sure any in-flight async mirror finishes before the engine is
    // torn down — otherwise the worker would dereference dangling state.
    {
        std::lock_guard lock{mirror_mutex_};
        if (load_thread_.joinable()) load_thread_.join();
    }
    // Every thread that could call these has been joined, and what they
    // capture is about to be destroyed.
    std::lock_guard lock{mutex_};
    preview_stopped_broadcaster_ = nullptr;
    event_fired_broadcaster_     = nullptr;
    next_item_broadcaster_       = nullptr;
    ui_state_broadcaster_        = nullptr;
}

void ProjectState::forget_sequenced_items() {
    {
        std::lock_guard slock{sequencer_mutex_};
        sequenced_items_.clear();
        ducks_.release_all();
        sequencer_epoch_.fetch_add(1, std::memory_order_acq_rel);
    }
    cancel_delayed_advances();
}

ProjectState::~ProjectState() {
    stop_background_work();

    // Tear down preview infrastructure on shutdown so the audio device gets
    // released cleanly.
    // The strip and the device belong to the preview bus now, and are torn
    // down with every other bus routing; only the auditioned cue is ours.
    if (!preview_cue_.empty()) {
        engine_.stop(preview_cue_);
        engine_.unload_cue(preview_cue_);
    }
}

// ---------------------------------------------------------------------------
// Single-item async audio load (#43)
// ---------------------------------------------------------------------------
// add_item() and update_item() must return promptly and must not hold mutex_
// across an audio decode: one large or network-mounted file used to stall every
// other request (play_item, stop, state, WS/HTTP handlers) for the whole decode.
//
// The split: under mutex_ we reserve the CueId and register a placeholder
// CueMeta (so the cue is immediately visible to find_cue / list_cues /
// item_to_cue_id and callers get a usable id synchronously), then queue the
// decode. The loader thread decodes with no ProjectState lock held and takes
// mutex_ again only for the cheap publish step.
// ---------------------------------------------------------------------------
audio::CueId ProjectState::begin_item_load_locked(const std::string& uuid, const json& item) {
    // What the item names, not where the file is: finding it stats the
    // filesystem, which the loader does with no lock held (#21).
    const std::string media_path  = json_get_or(item, "mediaPath", std::string{});
    const std::string server_path = json_get_or(item, "mediaServerPath", std::string{});
    if (uuid.empty() || (media_path.empty() && server_path.empty())) return {};

    const audio::CueId cue_id{engine_.new_cue_id()};

    // Placeholder metadata: the real artist/title/duration (and file_path)
    // arrive with the load. Seed the duration from the document so the
    // sequencer has something sane if the item is fired before the load lands.
    CueMeta meta;
    meta.id        = cue_id;
    meta.display_name = json_get_or(item, "displayName", std::string{});
    if (meta.display_name.empty())
        meta.display_name = util::path_to_utf8(
            util::utf8_to_path(media_path.empty() ? server_path : media_path).filename());
    meta.duration_seconds = json_get_or(item, "duration", 0.0);
    cues_.emplace(cue_id.value, std::move(meta));
    item_uuid_to_cue_[uuid] = cue_id;

    {
        std::lock_guard qlock{loader_mutex_};
        load_queue_.push_back(LoadRequest{uuid, cue_id, {}, media_path, server_path,
                                          json_get_or(document_, "folderPath", std::string{})});
        pending_load_uuids_.insert(uuid);
    }
    loader_cv_.notify_one();
    return cue_id;
}

void ProjectState::loader_loop() {
    for (;;) {
        LoadRequest req;
        {
            std::unique_lock qlock{loader_mutex_};
            loader_cv_.wait(qlock, [this] {
                return loaders_stop_ || !load_queue_.empty();
            });
            // On shutdown, drop whatever is still queued: those cues are about
            // to be torn down anyway, and the process shouldn't wait on them.
            if (loaders_stop_) return;
            req = std::move(load_queue_.front());
            load_queue_.pop_front();
        }

        // Guard the whole task — an exception escaping here would terminate the
        // process, and a decode touches the filesystem (network shares, removable
        // media) where anything can go wrong.
        try {
            // The expensive part, NO lock held: finding the file (it stats,
            // which a dead share makes ~21 s), decoder init, metadata read.
            if (req.path.empty()) {
                const json ref{{"mediaPath", req.media_path}, {"mediaServerPath", req.server_path}};
                req.path = resolve_media_path(ref, req.folder);
            }
            const auto loaded_id = engine_.load_cue_no_route(req.path, req.cue_id);
            const auto md        = meta::read_metadata(req.path);

            bool  publish   = false;
            bool  is_cart   = false;
            json  item_snap;
            {
                std::lock_guard lock{mutex_};
                // The item may have been removed, or its media swapped again,
                // while we were decoding. Either way this cue is now an orphan.
                auto it = item_uuid_to_cue_.find(req.uuid);
                const bool still_wanted =
                    it != item_uuid_to_cue_.end() && it->second == req.cue_id;

                if (!still_wanted || loaded_id.empty()) {
                    if (!loaded_id.empty()) engine_.unload_cue(loaded_id);
                    cues_.erase(req.cue_id.value);
                    if (!still_wanted) {
                        Logger::info("ProjectState: dropped stale load for uuid='{}'",
                                     req.uuid);
                    } else {
                        // Decode failed: drop the placeholder mapping too, so the
                        // item reads as "not loaded" rather than silently dead.
                        item_uuid_to_cue_.erase(req.uuid);
                        Logger::warn("ProjectState: failed to load item uuid='{}' ('{}')",
                                     req.uuid, util::path_to_utf8(req.path));
                    }
                } else {
                    auto cm_it = cues_.find(req.cue_id.value);
                    if (cm_it != cues_.end()) {
                        auto& meta = cm_it->second;
                        meta.file_path = req.path;
                        if (!md.title.empty()) meta.display_name = md.title;
                        meta.artist = md.artist;
                        meta.title  = md.title;
                        if (md.duration.count() > 0) {
                            meta.duration_seconds =
                                static_cast<double>(md.duration.count()) / 1000.0;
                        }
                    }
                    // Re-read the document node: the operator may have changed
                    // volume/fades/out point while the decode was running.
                    for_each_item(document_, [&](json& it2, const std::string&) {
                        if (it2.value("uuid", std::string{}) == req.uuid)
                            item_snap = it2;
                    });
                    if (item_snap.is_object())
                        apply_item_properties_locked(item_snap, req.cue_id);
                    // Cart-bound cues get primed below — they can be fired by a
                    // hotkey/MIDI at any moment and must be hot.
                    if (document_.contains("cartItems") &&
                        document_["cartItems"].is_array()) {
                        for (const auto& c : document_["cartItems"]) {
                            if (c.is_object() &&
                                c.value("itemUuid", std::string{}) == req.uuid) {
                                is_cart = true;
                                break;
                            }
                        }
                    }
                    publish = true;
                }
            }

            if (publish) {
                // Routing needs no ProjectState lock; apply_ltc_output_routing()
                // takes mutex_ itself, so it must run unlocked.
                engine_.ensure_default_routing();
                apply_ltc_output_routing();
                if (is_cart) {
                    if (auto* pi = engine_.find_cue(req.cue_id)) pi->prime();
                }
                Logger::info("ProjectState: loaded item uuid='{}' cue='{}'",
                             req.uuid, req.cue_id.value);
            }
        } catch (const std::exception& e) {
            Logger::error("ProjectState loader: uuid='{}' threw: {}", req.uuid, e.what());
        } catch (...) {
            Logger::error("ProjectState loader: uuid='{}' threw (unknown).", req.uuid);
        }

        // Release anyone waiting on this specific item (see wait_for_item_load).
        {
            std::lock_guard qlock{loader_mutex_};
            pending_load_uuids_.erase(req.uuid);
        }
        loader_done_cv_.notify_all();
    }
}

void ProjectState::stop_loaders() {
    {
        std::lock_guard qlock{loader_mutex_};
        loaders_stop_ = true;
    }
    loader_cv_.notify_all();
    if (loader_thread_.joinable()) loader_thread_.join();
    // Nothing will ever complete now — release any wait_for_item_load() caller.
    {
        std::lock_guard qlock{loader_mutex_};
        load_queue_.clear();
        pending_load_uuids_.clear();
    }
    loader_done_cv_.notify_all();
}

bool ProjectState::wait_for_item_load(const std::string& uuid,
                                      std::chrono::milliseconds timeout) {
    std::unique_lock qlock{loader_mutex_};
    if (pending_load_uuids_.find(uuid) == pending_load_uuids_.end()) return true;
    Logger::info("ProjectState: waiting for '{}' to finish loading", uuid);
    return loader_done_cv_.wait_for(qlock, timeout, [this, &uuid] {
        return pending_load_uuids_.find(uuid) == pending_load_uuids_.end();
    });
}

void ProjectState::start_async_mirror() {
    // Wait for any prior background mirror to finish before launching a new
    // one — overlapping mirrors against the same engine state would race.
    std::lock_guard mirror_lock{mirror_mutex_};
    if (load_thread_.joinable()) load_thread_.join();

    loading_audio_.store(true, std::memory_order_release);
    load_progress_loaded_.store(0, std::memory_order_release);
    load_progress_total_.store(0, std::memory_order_release);

    load_thread_ = std::thread([this] {
        // Items this pass actually loaded into the engine. They come out of
        // Phase 3 wired to the engine's default routing, which is not where
        // their bus says they belong — see the reroute at the bottom.
        std::vector<std::string> newly_loaded;
        try {
            // Phase 1: what to load. Finding the files stats the filesystem,
            // which a dead share makes ~21 s per server on Windows (forever on
            // an NFS hard mount), so it happens between two brief locks rather
            // than under one (#21): 1a copies what each item names, 1b finds
            // the files with no lock held, 1c reconciles with the engine.
            std::unordered_map<std::string, std::filesystem::path> wanted;
            std::unordered_set<std::string> cart_uuids;
            // LTC: per-item settings snapshotted here, the output resolved and
            // its feed opened between Phase 2/3.
            struct LtcItemSnap { bool enabled; std::string timecode; int fps_index; };
            std::unordered_map<std::string, LtcItemSnap> ltc_snaps;
            std::string ltc_output_name;
            std::unordered_map<std::string, std::filesystem::path> actually_wanted;
            // uuid -> (mediaPath, mediaServerPath) of every audio item naming media.
            using MediaRefs = std::pair<std::string, std::string>;
            const auto media_refs_of = [](const json& item) {
                return MediaRefs{json_get_or(item, "mediaPath", std::string{}),
                                 json_get_or(item, "mediaServerPath", std::string{})};
            };
            std::unordered_map<std::string, MediaRefs> refs;
            std::string folder;
            {
                std::lock_guard lock{mutex_};
                json& doc = document_;
                folder = json_get_or(doc, "folderPath", std::string{});
                for_each_item(doc, [&](json& item, const std::string&) {
                    if (item.value("type", std::string{}) != "audio") return;
                    const std::string uuid = item.value("uuid", std::string{});
                    if (uuid.empty()) return;
                    const auto r = media_refs_of(item);
                    if (!r.first.empty() || !r.second.empty()) refs.emplace(uuid, r);
                    // Snapshot LTC settings for this item.
                    ltc_snaps[uuid] = LtcItemSnap{
                        item.value("ltcEnabled",        false),
                        item.value("ltcStartTimecode",  std::string{"00:00:00:00"}),
                        item.value("ltcFrameRate",       4),
                    };
                });
                if (doc.contains("cartItems") && doc["cartItems"].is_array()) {
                    for (const auto& c : doc["cartItems"]) {
                        if (c.is_object()) {
                            const std::string u = c.value("itemUuid", std::string{});
                            if (!u.empty()) cart_uuids.insert(u);
                        }
                    }
                }
                // Snapshot the project-level LTC output name (D38: logical, not
                // a device — the machine's output map says what it means here).
                if (doc.contains("settings") && doc["settings"].is_object()) {
                    const auto& s = doc["settings"];
                    if (s.contains("ltcOutput") && s["ltcOutput"].is_string())
                        ltc_output_name = s["ltcOutput"].get<std::string>();
                }
            }

            // 1b: no lock.
            for (const auto& [uuid, r] : refs) {
                const json ref{{"mediaPath", r.first}, {"mediaServerPath", r.second}};
                auto path = resolve_media_path(ref, folder);
                if (!path.empty()) wanted.emplace(uuid, std::move(path));
            }

            // 1c: the document may have moved on while 1b ran. An item removed
            // or relinked since is not this pass's to load (update_item queues
            // its own), and only what is gone NOW is unloaded.
            {
                std::lock_guard lock{mutex_};
                std::unordered_map<std::string, MediaRefs> now;
                for_each_item(document_, [&](json& item, const std::string&) {
                    if (item.value("type", std::string{}) != "audio") return;
                    const std::string uuid = item.value("uuid", std::string{});
                    if (uuid.empty()) return;
                    const auto r = media_refs_of(item);
                    if (!r.first.empty() || !r.second.empty()) now.emplace(uuid, r);
                });
                for (auto it = wanted.begin(); it != wanted.end();) {
                    const auto n = now.find(it->first);
                    if (n == now.end() || n->second != refs[it->first]) it = wanted.erase(it);
                    else ++it;
                }

                const auto unload = [&](decltype(item_uuid_to_cue_)::iterator it) {
                    engine_.unload_cue(it->second);
                    cues_.erase(it->second.value);
                    forget_primed_cue_locked(it->second);
                    return item_uuid_to_cue_.erase(it);
                };
                // Unload missing cues
                for (auto it = item_uuid_to_cue_.begin(); it != item_uuid_to_cue_.end();)
                    it = now.count(it->first) ? std::next(it) : unload(it);

                // Load what isn't loaded yet, and reload a cue whose item now
                // names a different file: a replaced document keeps its uuids,
                // so the uuid alone kept the OLD audio playing (#22). A cue
                // still loading (no file_path yet) is left to its own load.
                for (auto& [u, p] : wanted) {
                    if (auto it = item_uuid_to_cue_.find(u); it != item_uuid_to_cue_.end()) {
                        const auto cm = cues_.find(it->second.value);
                        if (cm == cues_.end() || cm->second.file_path.empty() ||
                            cm->second.file_path == p)
                            continue;
                        Logger::info("ProjectState: '{}' now names '{}'; reloading", u,
                                     util::path_to_utf8(p));
                        unload(it);
                    }
                    actually_wanted.emplace(u, p);
                }
            }

            // Phase 2: parallel decoder init. NO project mutex — load_cue_no_route
            // only takes the engine's own internal lock. /api/project,
            // /api/cues, /api/project/progress all stay responsive while
            // we're here. The OS file I/O is what dominates anyway.
            load_progress_total_.store(actually_wanted.size(), std::memory_order_release);
            load_progress_loaded_.store(0, std::memory_order_release);

            const unsigned hw = std::thread::hardware_concurrency();
            const std::size_t concurrency = (hw <= 1) ? 1u : static_cast<std::size_t>(hw - 1);
            Logger::info("ProjectState: async-mirroring {} items ({} workers).",
                         actually_wanted.size(), concurrency);

            struct Loaded {
                std::string uuid;
                std::filesystem::path path;
                audio::CueId cue_id;
                meta::AudioFileMetadata md;
            };
            std::vector<std::future<Loaded>> in_flight;
            std::vector<Loaded> done;
            done.reserve(actually_wanted.size());
            auto drain_one = [&]() {
                if (in_flight.empty()) return;
                done.push_back(in_flight.front().get());
                in_flight.erase(in_flight.begin());
                load_progress_loaded_.fetch_add(1, std::memory_order_release);
            };
            for (auto& [uuid, path] : actually_wanted) {
                if (in_flight.size() >= concurrency) drain_one();
                in_flight.push_back(std::async(std::launch::async,
                    [this, u = uuid, p = path]() -> Loaded {
                        // The tags here too: read under the project lock, as
                        // they were, they held up GO and Stop for as long as
                        // a slow network share took to give them all.
                        return { u, p, engine_.load_cue_no_route(p), meta::read_metadata(p) };
                    }));
            }
            while (!in_flight.empty()) drain_one();

            // Phase 2.5: resolve the LTC output and open its feed BEFORE we take
            // the mutex again in Phase 3. Doing it here (no lock held) avoids a
            // deadlock, because ensure_ltc_routing() acquires mutex_ internally.
            {
                bool any_ltc_enabled = false;
                for (auto& [_, ls] : ltc_snaps)
                    if (ls.enabled) { any_ltc_enabled = true; break; }
                if (any_ltc_enabled && !ltc_output_name.empty())
                    ensure_ltc_routing(ltc_output_name);
            }

            // Phase 3: register results + metadata under lock. Cheap because
            // the heavy I/O is already done — this is just hashtable inserts
            // and a single routing rebuild.
            {
                std::lock_guard lock{mutex_};
                for (auto& l : done) {
                    if (l.cue_id.empty()) {
                        Logger::warn("ProjectState: load failed uuid='{}'", l.uuid);
                        continue;
                    }
                    item_uuid_to_cue_.emplace(l.uuid, l.cue_id);
                    newly_loaded.push_back(l.uuid);

                    CueMeta meta;
                    meta.id           = l.cue_id;
                    meta.file_path    = l.path;
                    const auto& md    = l.md;
                    meta.display_name = md.title.empty()
                                          ? util::path_to_utf8(l.path.filename())
                                          : md.title;
                    meta.artist       = md.artist;
                    meta.title        = md.title;
                    meta.duration_seconds =
                        static_cast<double>(md.duration.count()) / 1000.0;
                    cues_.emplace(l.cue_id.value, std::move(meta));
                }

                // Apply per-item audio properties to the engine cues we just
                // registered (including LTC settings).
                for_each_item(document_,
                    [&](json& it, const std::string&) {
                        if (it.value("type", std::string{}) != "audio") return;
                        const std::string uuid = it.value("uuid", std::string{});
                        auto cit = item_uuid_to_cue_.find(uuid);
                        if (cit == item_uuid_to_cue_.end()) return;
                        auto* cue = engine_.find_cue(cit->second);
                        if (!cue) return;
                        if (it.contains("volume") && it["volume"].is_number()) {
                            const float lin = it["volume"].get<float>();
                            const float db  = (lin <= 0.0001f) ? -120.0f :
                                                20.0f * std::log10(lin);
                            ducks_.set_own_level(cit->second, db, audio::PlaybackItem::kDefaultGainRamp);
                        }
                        if (it.contains("playFade") && it["playFade"].is_number()) {
                            cue->set_fade_in(std::chrono::milliseconds{
                                static_cast<long long>(it["playFade"].get<double>() * 1000.0)});
                        }
                        apply_item_fade_outs(*cue, it);
                        apply_item_envelope(*cue, it);
                        if (it.contains("outPoint") && it["outPoint"].is_number()) {
                            cue->set_out_point_seconds(it["outPoint"].get<double>());
                        }

                        // LTC: configure on the PlaybackItem and route its
                        // synthetic channel to the LTC strip (which Phase 2.5
                        // opened, and which ltc_routing_ now describes).
                        auto ls_it = ltc_snaps.find(uuid);
                        if (ls_it != ltc_snaps.end() && ls_it->second.enabled) {
                            const auto& ls = ls_it->second;
                            const auto offset = parse_smpte_timecode_to_ns(ls.timecode, ls.fps_index);
                            cue->set_ltc_enabled(true);
                            cue->set_ltc_frame_rate(fps_index_to_rate(ls.fps_index));
                            cue->set_ltc_offset(offset);
                            // Persist into CueMeta so /api/cues reflects the setting.
                            auto cm_it = cues_.find(cit->second.value);
                            if (cm_it != cues_.end()) {
                                cm_it->second.ltc_enabled           = true;
                                cm_it->second.ltc_frame_rate_index  = ls.fps_index;
                                cm_it->second.ltc_offset_ns         = offset;
                                cm_it->second.ltc_start_timecode    = ls.timecode;
                            }
                            // Route the LTC synthetic channel to the LTC strip.
                            // Inactive means the output resolved to nothing, so
                            // there is nowhere to send timecode and the cue
                            // simply plays without it.
                            if (ltc_routing_.active) {
                                const auto ltc_ch = static_cast<audio::ChannelIndex>(
                                    cue->source_channel_count() - 1);
                                engine_.route_item_source_to_mixer(
                                    cit->second, ltc_ch, ltc_routing_.mixer, 0.0f);
                            }
                        }
                    });

                // Now that properties like ltc_enabled are applied, establish
                // default routing. This ensures LTC channels aren't mistakenly
                // routed to the Main mixer.
                engine_.ensure_default_routing();
            }

            // Phase 4: prime cart cues (also unlocked — engine handles its own).
            //
            // ONCE PER CUE, not once per mirror. Priming seeks the decoder and
            // decodes two seconds, and this ran for every cart binding every
            // time the mirror did — which is every save, because the client
            // round-trips the whole document. Sixteen cart cues meant sixteen
            // std::async threads all seeking and decoding at once, on a machine
            // that was in the middle of a show, for no benefit: the cue was
            // already primed and nothing had changed.
            //
            // A cue is dropped from the set when it is unloaded, so a genuinely
            // new or replaced cue still gets primed.
            std::vector<std::future<void>> prime_futures;
            for (const auto& uuid : cart_uuids) {
                audio::CueId cue;
                {
                    std::lock_guard lock{mutex_};
                    auto it = item_uuid_to_cue_.find(uuid);
                    if (it == item_uuid_to_cue_.end()) continue;
                    if (!primed_cues_.insert(it->second.value).second) continue;
                    cue = it->second;
                }
                prime_futures.push_back(std::async(std::launch::async,
                    [this, cue]() {
                        if (auto* pi = engine_.find_cue(cue)) pi->prime();
                    }));
            }
            for (auto& f : prime_futures) f.get();
            if (!prime_futures.empty()) {
                Logger::info("ProjectState: primed {} cart cue(s).", prime_futures.size());
            }
        } catch (const std::exception& e) {
            Logger::error("async mirror threw: {}", e.what());
        }
        // Apply the output-target brickwall ceiling configured for this project.
        //
        // ONLY WHAT CHANGED, field by field. This block runs at the end of
        // every mirror, and the mirror runs on every save — and re-applying an
        // unchanged ceiling was never the no-op it looked like. The engine's
        // set_master_ceiling_db() reconfigures the master limiters, and
        // Limiter::configure() zeroes the lookahead delay line and snaps the
        // gain envelope — five milliseconds of hard silence punched into the
        // house output, on both masters, on every save. That was the save-time
        // pop the seam detector finally caught: a step the size of the
        // programme material, at a block boundary, only when a save carried a
        // document. The meter setters walk every strip and reset meter state
        // the same way; cheaper, but just as pointless when nothing moved.
        //
        // patch_settings() applies these live when the operator changes them
        // and keeps applied_engine_settings_ in step, so the save that follows
        // a settings edit does not apply the same value a second time.
        //
        // In its own try: this is a bare worker thread, so one mistyped value
        // in a show file would otherwise end the process on open.
        try {
            json settings_snap;
            {
                std::lock_guard lock{mutex_};
                settings_snap = document_.value("settings", json::object());
            }
            const auto levels = compute_output_target_levels(settings_snap);
            AppliedEngineSettings next;
            next.ceiling_db      = levels.value("limiterCeilingDb", -0.3f);
            const auto disable_limiter = settings_snap.find("disableLimiter");
            next.limiter_enabled = !(disable_limiter != settings_snap.end() &&
                                     disable_limiter->is_boolean() &&
                                     disable_limiter->get<bool>());
            next.ballistics      = meter_ballistics_from_settings(settings_snap);
            // Computed rather than applied here: this block already owns the
            // diffing against applied_engine_settings_, so it asks the gate
            // what it wants and folds the answer into the same comparison.
            std::tie(next.true_peak, next.loudness) = meter_gate_for(settings_snap);

            std::lock_guard alock{applied_engine_settings_mutex_};
            const auto& prev = applied_engine_settings_;
            if (!prev || prev->ceiling_db != next.ceiling_db)
                engine_.set_master_ceiling_db(next.ceiling_db);
            if (!prev || prev->limiter_enabled != next.limiter_enabled)
                engine_.set_limiter_enabled(next.limiter_enabled);
            if (!prev ||
                prev->ballistics.attack_ms     != next.ballistics.attack_ms ||
                prev->ballistics.release_ms    != next.ballistics.release_ms ||
                prev->ballistics.rms_window_ms != next.ballistics.rms_window_ms)
                engine_.set_meter_ballistics(next.ballistics);
            if (!prev || prev->true_peak != next.true_peak)
                engine_.set_true_peak_metering(next.true_peak);
            if (!prev || prev->loudness != next.loudness)
                engine_.set_loudness_metering(next.loudness);
            applied_engine_settings_ = next;
        } catch (const std::exception& e) {
            Logger::error("async mirror: applying engine settings failed: {}", e.what());
        }
        // Honour the project's default output device: re-pin every non-override
        // cue from Main (the OS default device, where ensure_default_routing()
        // above parked them) to the selected device. Previously this ran only
        // when the user changed the setting, so on load the project's chosen
        // device was ignored until re-selected. (#30)
        try {
            apply_default_device_routing();
        } catch (const std::exception& e) {
            Logger::error("async mirror: default device routing failed: {}", e.what());
        }

        // Bus assignment is the last word on where an item goes, so it is
        // applied last — after ensure_default_routing() and the legacy
        // default-device pass have both had their say.
        //
        // Until this ran, an item carrying a busId sat on the engine's default
        // routing from the moment the project opened until the first time it
        // was played, because only play_item() consulted resolve_item_bus().
        // That is audible before a single GO: PFL and the bus meters were
        // reading the wrong strip, and an item assigned to a bus with its own
        // output was still wired to the house pair.
        //
        // Only the items this pass loaded. An ordinary save re-runs the mirror
        // with nothing new to load, and re-patching every cue in the project on
        // every save is exactly the churn §0.7 warns about — items already in
        // the engine keep the routing their bus assignment gave them, which
        // assign_item_bus() maintains through reroute_items_to_buses().
        if (!newly_loaded.empty()) {
            try {
                reroute_items_to_buses(newly_loaded);
            } catch (const std::exception& e) {
                Logger::error("async mirror: bus routing failed: {}", e.what());
            }
        }
        loading_audio_.store(false, std::memory_order_release);
    });
}

void ProjectState::reset() {
    // Drop queued single-item loads and let any in-flight decode finish before
    // we clear the tables (#43). A load that published after the reset would
    // resurrect a cue belonging to the project we just closed.
    {
        std::unique_lock qlock{loader_mutex_};
        for (const auto& req : load_queue_) pending_load_uuids_.erase(req.uuid);
        load_queue_.clear();
        loader_done_cv_.wait_for(qlock, std::chrono::seconds{20}, [this] {
            return pending_load_uuids_.empty();
        });
    }
    // Release anyone waiting on a load we just cancelled.
    loader_done_cv_.notify_all();

    // Quiesce any in-flight async mirror BEFORE taking mutex_. The mirror
    // worker acquires mutex_ in its phases, so joining it while we held the
    // lock would deadlock. mirror_mutex_ also serialises us against a
    // concurrent start_async_mirror(). Without this, a half-finished mirror
    // would repopulate cues_/item_uuid_to_cue_ right after we clear them and
    // leave dangling engine cues — the source of the crash when the next
    // project is opened.
    {
        std::lock_guard mirror_lock{mirror_mutex_};
        if (load_thread_.joinable()) load_thread_.join();
    }
    loading_audio_.store(false, std::memory_order_release);
    load_progress_loaded_.store(0, std::memory_order_release);
    load_progress_total_.store(0, std::memory_order_release);

    // Drop the sequencer's tracking list so its 50 ms loop stops dereferencing
    // cues we're about to unload (auto-advance / crossfade against a project
    // we've just closed).
    forget_sequenced_items();
    // Nor may a marker scheduled for the old project fire into the new one,
    // or a fade it started keep moving the new one's bus.
    if (events_) {
        events_->cancel_all();
        events_->reset_plugins();
    }
    if (remote_levels_) remote_levels_->forget();

    std::unique_lock lock{mutex_};
    next_item_override_.clear(); next_item_override_manual_ = false;
    event_bus_overrides_.clear();   // they were the old show's
    event_settings_overrides_.clear();

    // Stop and unload every engine cue. Clearing the bookkeeping maps alone is
    // not enough — the PlaybackItems live in the engine and keep playing until
    // explicitly unloaded, which is why a closed project kept making sound.
    engine_.stop_all();
    for (auto& [_, id] : item_uuid_to_cue_) engine_.unload_cue(id);

    // Tear down any active preview cue too (its decoder outlives the maps).
    const bool had_preview = !preview_cue_.empty();
    if (had_preview) {
        engine_.stop(preview_cue_);
        engine_.unload_cue(preview_cue_);
        preview_cue_ = {};
    }
    preview_item_uuid_.clear();
    for (const auto& id : retired_preview_cues_) engine_.unload_cue(id);
    retired_preview_cues_.clear();
    auto preview_stopped_cb = had_preview ? preview_stopped_broadcaster_
                                          : std::function<void()>{};

    cues_.clear();
    mixers_.clear();
    item_routes_.clear();
    mixer_routes_.clear();
    master_assignments_.clear();
    item_uuid_to_cue_.clear();
    primed_cues_.clear();
    release_device_routings_locked();
    // The LTC feed goes too, but materialise_buses() below is what does it —
    // it owns the master-pair rewind, and the feed holds one of those pairs.
    // The outgoing project's strips are NOT torn down here: materialise_buses()
    // below does that, outside the lock, as it does on every load — and
    // creates the default desk in their place.
    buses_.clear();
    // The selection and the trigger-order stamps belong to the project that is
    // going away; carrying them into the next one would leave control surfaces
    // pointing at uuids that no longer exist. Show Mode and the locale are
    // operator preferences, not project data, so they survive the reset.
    selected_item_uuid_.clear();
    item_trigger_seq_.clear();
    project_name_ = "Untitled";
    project_file_path_.clear();
    document_ = default_empty_document();
    // A brand-new project still has a master and a preview bus (D35), so
    // /api/buses and the mixer are never looking at an empty desk.
    load_buses_locked();
    write_buses_to_document_locked();
    // The defaults are not a migration: nothing was rewritten on anyone's
    // behalf, so the next load reports only what IT had to do.
    pending_bus_migration_ = {};
    apply_to_engine_locked();
    lock.unlock();
    if (preview_stopped_cb) preview_stopped_cb();
    // Strips for the default desk, with the house pair wired (round-1
    // finding 7: a closed project used to leave the rail empty until the
    // next load). Outside the lock: every engine call takes its own.
    materialise_buses();
}

json ProjectState::default_empty_document() {
    // Mirror the client-side `Project` interface defaults so a fresh server
    // session looks identical to what `createNewProject` would have produced
    // on the client side. Field names are camelCase to match the client.
    return json{
        {"name",          "Untitled"},
        {"version",       kDocumentVersion},
        {"folderPath",    ""},
        {"items",         json::array()},
        {"cartItems",     json::array()},
        {"cartSlotKeys",  json::object()},
        {"playbackKeys",  json::object()},
        {"cartOnlyItems", json::array()},
        {"showId",        random_event_id()},
        // No "theme" (U4): a colour scheme belongs to whoever is looking at
        // the screen, so a blank document has nothing to say about one.
        // No device names at all: where audio goes is the master bus's
        // output, pre-listen goes to the preview bus, timecode goes to
        // ltcOutput, and the binding from a logical output to hardware
        // belongs to the machine, not the show. D21's last exception closed
        // with D38.
        {"settings",      json{
            {"ltcOutput",           nullptr},
        }},
        {"createdAt",     ""},
        {"lastModified",  ""},
    };
}

bool ProjectState::is_client_document(const json& doc) const {
    // Client-format heuristics: camelCase top-level fields that are unique
    // to the Electron client's `Project` interface and not present in the
    // server's snake_case schema_version 2 format.
    if (!doc.is_object()) return false;
    // Rule out the two formats that are definitely not client documents first,
    // so the `items` test below can be a plain shape check rather than a
    // content one. Anything carrying schema_version speaks the server's own
    // snake_case schema; anything carrying the 1.x collections is legacy (the
    // same keys is_legacy_document() looks for).
    if (doc.contains("schema_version")) return false;
    if (doc.contains("carts") || doc.contains("playlist") ||
        doc.contains("cues_legacy")) {
        return false;
    }
    // An `items` ARRAY is the client format, empty or not. Requiring a
    // populated item here meant a brand-new project — `items: []`, no carts —
    // fell through to the legacy branch and had its whole document replaced by
    // the default, silently discarding name, theme and settings.
    if (doc.contains("items") && doc["items"].is_array()) return true;
    if (doc.contains("cartItems") || doc.contains("cartSlotKeys") ||
        doc.contains("cartOnlyItems")) {
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Document walker — visits every item (audio + group) in the document, depth
// first. Visits the item itself then recurses into group children.
// ---------------------------------------------------------------------------
void ProjectState::for_each_item(json& doc,
                                 const std::function<void(json&, const std::string&)>& visit) {
    std::function<void(json&, const std::string&)> walk;
    walk = [&](json& arr, const std::string& parent_uuid) {
        if (!arr.is_array()) return;
        for (auto& it : arr) {
            if (!it.is_object()) continue;
            visit(it, parent_uuid);
            if (it.value("type", std::string{}) == "group" &&
                it.contains("children") && it["children"].is_array()) {
                walk(it["children"], it.value("uuid", std::string{}));
            }
        }
    };
    if (doc.contains("items") && doc["items"].is_array()) {
        walk(doc["items"], "");
    }
    // cartOnlyItems are flat (no groups inside) but use the same walker for
    // consistency.
    if (doc.contains("cartOnlyItems") && doc["cartOnlyItems"].is_array()) {
        for (auto& it : doc["cartOnlyItems"]) {
            if (it.is_object()) visit(it, "");
        }
    }
}

// ---------------------------------------------------------------------------
// Unload the engine cues whose audio item has left the document. By uuid
// alone: no file is looked at, since the caller holds mutex_ (#21).
// ---------------------------------------------------------------------------
void ProjectState::unload_gone_cues_locked() {
    std::unordered_set<std::string> present;
    for_each_item(document_, [&](json& item, const std::string&) {
        if (item.value("type", std::string{}) != "audio") return;
        const std::string uuid = item.value("uuid", std::string{});
        if (!uuid.empty()) present.insert(uuid);
    });
    for (auto it = item_uuid_to_cue_.begin(); it != item_uuid_to_cue_.end();) {
        if (present.count(it->first)) { ++it; continue; }
        engine_.unload_cue(it->second);
        cues_.erase(it->second.value);
        forget_primed_cue_locked(it->second);
        it = item_uuid_to_cue_.erase(it);
    }
}

// ---------------------------------------------------------------------------
// Push one document item's engine-visible properties onto its PlaybackItem.
// Caller holds mutex_. No-op when the cue isn't in the engine (yet) — that is
// the normal state for an item whose background decode is still in flight; the
// loader calls this again once the cue exists.
// ---------------------------------------------------------------------------
void ProjectState::apply_item_properties_locked(const json& item,
                                                const audio::CueId& cue_id) {
    auto* cue = engine_.find_cue(cue_id);
    if (!cue) return;

    // volume: 0..2 linear (matches the client). Engine takes dB.
    if (item.contains("volume") && item["volume"].is_number()) {
        const float lin = item["volume"].get<float>();
        const float db  = (lin <= 0.0001f) ? -120.0f :
                            20.0f * std::log10(lin);
        ducks_.set_own_level(cue_id, db, audio::PlaybackItem::kDefaultGainRamp);
    }
    if (item.contains("playFade") && item["playFade"].is_number()) {
        cue->set_fade_in(std::chrono::milliseconds{
            static_cast<long long>(item["playFade"].get<double>() * 1000.0)});
    }
    apply_item_fade_outs(*cue, item);
    apply_item_envelope(*cue, item);
    // outPoint: when set (> 0), engine fades out as the playhead reaches
    // that time instead of running to the file end.
    if (item.contains("outPoint") && item["outPoint"].is_number()) {
        cue->set_out_point_seconds(item["outPoint"].get<double>());
    } else {
        cue->set_out_point_seconds(0.0);  // disabled
    }

    // LTC: configure enabled/rate/offset on the PlaybackItem.
    // Routing of the synthetic LTC channel to the ltcOutput is done by the
    // caller after it releases mutex_ (via apply_ltc_output_routing()).
    const bool ltc_on = item.value("ltcEnabled", false);
    const std::string tc_str = item.value("ltcStartTimecode",
                                           std::string{"00:00:00:00"});
    const int fps_idx = item.value("ltcFrameRate", 4);
    cue->set_ltc_enabled(ltc_on);
    if (ltc_on) {
        const auto offset = parse_smpte_timecode_to_ns(tc_str, fps_idx);
        cue->set_ltc_frame_rate(fps_index_to_rate(fps_idx));
        cue->set_ltc_offset(offset);
        auto cm_it = cues_.find(cue_id.value);
        if (cm_it != cues_.end()) {
            cm_it->second.ltc_enabled          = true;
            cm_it->second.ltc_frame_rate_index = fps_idx;
            cm_it->second.ltc_offset_ns        = offset;
            cm_it->second.ltc_start_timecode   = tc_str;
        }
    }
}

// ---------------------------------------------------------------------------
// Cue mutations (control thread)
// ---------------------------------------------------------------------------
audio::CueId ProjectState::add_cue_from_file(const std::filesystem::path& file,
                                             std::string display_name) {
    // De-dupe: if a cue is already loaded for this file path (typical case
    // is the project mirror loading every item up front), reuse it instead
    // of creating a parallel engine cue. Without this, the legacy
    // ServerHowl path creates a *second* cue for every project item, and
    // play(cue_id) on that orphan bypasses ProjectState::play_item — which
    // is what carries duckingBehavior / inPoint / fades / endBehavior into
    // the engine. The user-visible symptom is in/out points and Up Next
    // not firing.
    {
        std::error_code ec;
        const auto canonical = std::filesystem::weakly_canonical(file, ec);
        const auto& want = ec ? file : canonical;
        // Canonicalising stats each path, so not under the lock (#21).
        std::vector<std::pair<std::string, std::filesystem::path>> loaded;
        {
            std::lock_guard lock{mutex_};
            for (const auto& [id, c] : cues_) loaded.emplace_back(id, c.file_path);
        }
        for (const auto& [id, path] : loaded) {
            if (path.empty()) continue;   // still loading: nothing to compare
            std::error_code ec2;
            const auto have = std::filesystem::weakly_canonical(path, ec2);
            const auto& cmp = ec2 ? path : have;
            if (cmp == want) return audio::CueId{id};
        }
    }
    const auto cue_id = engine_.load_cue(file);
    if (cue_id.empty()) return {};

    // Populate artist/title/duration via TagLib (best-effort; never fatal).
    const auto md = meta::read_metadata(file);

    std::lock_guard lock{mutex_};
    CueMeta meta;
    meta.id           = cue_id;
    meta.display_name = display_name.empty()
                          ? (md.title.empty() ? util::path_to_utf8(file.filename()) : md.title)
                          : std::move(display_name);
    meta.file_path    = file;
    meta.artist       = md.artist;
    meta.title        = md.title;
    meta.duration_seconds = static_cast<double>(md.duration.count()) / 1000.0;
    cues_.emplace(cue_id.value, std::move(meta));
    return cue_id;
}

void ProjectState::remove_cue(const audio::CueId& id) {
    // Don't unload a cue that belongs to a project item — multiple
    // ServerHowl instances on the client may share it (add_cue_from_file
    // dedupes by path), and removing it would yank audio out from under
    // a sibling that's still using it.
    {
        std::lock_guard lock{mutex_};
        for (const auto& [_, cue_id] : item_uuid_to_cue_) {
            if (cue_id.value == id.value) return;
        }
    }
    engine_.unload_cue(id);
    std::lock_guard lock{mutex_};
    cues_.erase(id.value);
    item_routes_.erase(std::remove_if(item_routes_.begin(), item_routes_.end(),
                                       [&](const RouteSendV2& /*r*/){
                                           // can't easily tell which cue this belonged to without
                                           // tagging — for now we just drop nothing here. The engine
                                           // already dropped the cue's routes when unload_cue ran.
                                           return false;
                                       }),
                       item_routes_.end());
}

void ProjectState::rename_cue(const audio::CueId& id, std::string new_name) {
    std::lock_guard lock{mutex_};
    auto it = cues_.find(id.value);
    if (it == cues_.end()) return;
    it->second.display_name = std::move(new_name);
}

void ProjectState::set_cue_gain_db(const audio::CueId& id, float db) {
    ducks_.set_own_level(id, db, audio::PlaybackItem::kDefaultGainRamp);
    std::lock_guard lock{mutex_};
    auto it = cues_.find(id.value);
    if (it != cues_.end()) it->second.gain_db = db;
}

void ProjectState::set_cue_fade_in(const audio::CueId& id, std::chrono::milliseconds d) {
    if (auto* item = engine_.find_cue(id)) item->set_fade_in(d);
    std::lock_guard lock{mutex_};
    auto it = cues_.find(id.value);
    if (it != cues_.end()) it->second.fade_in_ms = d;
}

void ProjectState::set_cue_fade_out(const audio::CueId& id, std::chrono::milliseconds d) {
    if (auto* item = engine_.find_cue(id)) item->set_fade_out(d);
    std::lock_guard lock{mutex_};
    auto it = cues_.find(id.value);
    if (it != cues_.end()) it->second.fade_out_ms = d;
}

void ProjectState::set_cue_ltc(const audio::CueId& id, bool enabled, int fps_index,
                                std::chrono::nanoseconds offset) {
    if (auto* item = engine_.find_cue(id)) {
        item->set_ltc_enabled(enabled);
        item->set_ltc_frame_rate(fps_index_to_rate(fps_index));
        item->set_ltc_offset(offset);
    }
    std::lock_guard lock{mutex_};
    auto it = cues_.find(id.value);
    if (it == cues_.end()) return;
    it->second.ltc_enabled = enabled;
    it->second.ltc_frame_rate_index = fps_index;
    it->second.ltc_offset_ns = offset;
}

// ---------------------------------------------------------------------------
// LTC output routing (D38)
//
// Timecode goes to a LOGICAL output, resolved by exactly the rule every bus
// uses: the output map wins; an unmapped name is a device name only if that
// device is actually present; otherwise nothing. Called from outside the mutex
// so ensure_ltc_routing (which acquires it) can safely do its work.
// ---------------------------------------------------------------------------
void ProjectState::apply_ltc_output_routing() {
    // 1. Under a brief lock, gather: the configured LTC output name and the
    //    list of LTC-enabled cues with their LTC channel index.
    std::string ltc_output;
    std::vector<std::pair<audio::CueId, audio::ChannelIndex>> ltc_routes;
    {
        std::lock_guard lock{mutex_};
        if (document_.contains("settings") && document_["settings"].is_object()) {
            const auto& s = document_["settings"];
            if (s.contains("ltcOutput") && s["ltcOutput"].is_string())
                ltc_output = s["ltcOutput"].get<std::string>();
        }
        if (!ltc_output.empty()) {
            for (auto& [uuid, cue_id] : item_uuid_to_cue_) {
                auto* pi = engine_.find_cue(cue_id);
                if (!pi || !pi->desc().ltc_enabled) continue;
                // The LTC synthetic channel is always the last source channel.
                const auto ltc_ch = static_cast<audio::ChannelIndex>(
                    pi->source_channel_count() - 1);
                ltc_routes.push_back({cue_id, ltc_ch});
            }
        }
    }

    // The output going away (or emptying) has to take the feed with it, or a
    // show that switches timecode off keeps a strip assigned to the interface
    // and keeps sending to it. Done before the early return for that reason.
    if (ltc_output.empty()) {
        std::lock_guard lock{mutex_};
        release_ltc_routing_locked();
        return;
    }
    if (ltc_routes.empty()) return;

    // 2. Resolve the name and make sure the feed exists (acquires/releases
    //    mutex_ internally — safe because we're not holding it here).
    const auto ltc_mixer = ensure_ltc_routing(ltc_output);
    if (ltc_mixer.empty()) return;

    // 3. Route each LTC channel to the LTC strip (engine ops; no mutex
    //    needed — the engine has its own independent synchronisation).
    for (auto& [cue_id, ltc_ch] : ltc_routes)
        engine_.route_item_source_to_mixer(cue_id, ltc_ch, ltc_mixer, 0.0f);
}

audio::MixerChannelId ProjectState::ensure_ltc_routing(const std::string& output_name) {
    if (output_name.empty()) {
        std::lock_guard lock{mutex_};
        release_ltc_routing_locked();
        return {};
    }

    // What this machine says the name means. `false` withholds the default
    // device deliberately, and it is the whole point of the unit: Main Out
    // unmapped IS the default device, and the default device is the house.
    // Timecode in the house is a squeal over the programme — the same class of
    // accident as PFL in the house, which is why the preview bus passes false
    // too. An LTC output this venue cannot provide is silent.
    const auto channels = resolve_output_channels(output_name, false);

    {
        std::lock_guard lock{mutex_};
        if (channels.empty()) {
            if (ltc_routing_.active) {
                Logger::warn("LTC output '{}' is no longer available on this machine — "
                             "timecode is silent", output_name);
            } else {
                Logger::warn("LTC output '{}' is not in the output map and names no "
                             "present device, so timecode is silent — map it, or point "
                             "settings.ltcOutput somewhere else", output_name);
            }
            release_ltc_routing_locked();
            return {};
        }
        // Already wired exactly here: leave it alone. Tearing a running feed
        // down and rebuilding it would gap the timecode a receiver is locked
        // to, and every save re-materialises the desk.
        if (ltc_routing_.active && ltc_routing_.output_name == output_name &&
            ltc_routing_.wired.size() == channels.size() &&
            std::equal(ltc_routing_.wired.begin(), ltc_routing_.wired.end(),
                       channels.begin(),
                       [](const OutputMap::Channel& a, const OutputMap::Channel& b) {
                           return a.device == b.device && a.hw_channel == b.hw_channel;
                       })) {
            return ltc_routing_.mixer;
        }
        // Anything else — a different name, or the same name now meaning
        // different hardware — is a move, so the old feed goes first.
        release_ltc_routing_locked();
    }

    // Open the device and build the strip with the lock released: every engine
    // API takes its own, and ensure_device_routing's ordering lesson applies
    // here too — create the strip before reserving the pair, so a refused
    // strip costs nothing to unwind.
    const auto dev = engine_.open_device_by_name(channels.front().device);
    if (dev.empty()) {
        Logger::warn("LTC output '{}': could not open device '{}'; timecode is silent",
                     output_name, channels.front().device);
        return {};
    }
    const auto mixer = engine_.create_mixer_channel("LTC: " + output_name);
    if (mixer.empty()) {
        Logger::error("LTC output '{}': no mixer strip available; timecode is silent",
                      output_name);
        return {};
    }

    audio::MasterChannelIndex master_l = 0;
    audio::MasterChannelIndex master_r = 0;
    bool exhausted = false;
    {
        std::lock_guard lock{mutex_};
        if (!allocate_master_pair_locked(master_l, master_r)) {
            Logger::error("LTC output '{}': out of master channels (next={}, bus_width={}); "
                          "timecode is silent", output_name, next_override_master_,
                          engine_.config().master_channels);
            exhausted = true;   // unwound outside the lock, as the engine takes its own
        }
    }
    if (exhausted) {
        engine_.remove_mixer_channel(mixer);
        return {};
    }

    // Assign each master lane to the hardware channel the map named. A
    // one-channel mapping is honoured as one channel: a dedicated mono
    // timecode feed is the normal way an interface carries LTC, and putting it
    // on a second output the map did not ask for would waste a channel that
    // may well be carrying programme.
    engine_.assign_master_to_device(master_l, dev, channels[0].hw_channel);
    engine_.route_mixer_to_master(mixer, master_l, 0.0f, 0);
    if (channels.size() > 1) {
        engine_.assign_master_to_device(master_r, dev, channels[1].hw_channel);
        engine_.route_mixer_to_master(mixer, master_r, 0.0f, 1);
    }

    {
        std::lock_guard lock{mutex_};
        ltc_routing_ = LtcRouting{output_name, channels, dev, mixer,
                                  master_l, master_r, true};
    }
    Logger::info("LTC output '{}' → strip '{}' on device '{}' channel(s) {}{}",
                 output_name, mixer.value, channels.front().device,
                 channels[0].hw_channel,
                 channels.size() > 1 ? "/" + std::to_string(channels[1].hw_channel) : "");
    return mixer;
}

void ProjectState::release_ltc_routing_locked() {
    if (!ltc_routing_.active) return;
    // remove_mixer_channel() drops the strip's mixer->master sends and any
    // item->mixer sends aimed at it, so only the master->device assignments
    // need clearing explicitly — the same contract release_device_routings_-
    // locked() relies on.
    engine_.remove_mixer_channel(ltc_routing_.mixer);
    engine_.clear_master_assignment(ltc_routing_.master_l);
    if (ltc_routing_.wired.size() > 1)
        engine_.clear_master_assignment(ltc_routing_.master_r);
    release_master_pair_locked(ltc_routing_.master_l);
    Logger::debug("released the LTC feed for output '{}'", ltc_routing_.output_name);
    ltc_routing_ = LtcRouting{};
}

// ---------------------------------------------------------------------------
// Default output device routing — re-route all cues that have no per-item
// deviceOverride to the newly selected defaultOutputDevice. Called from
// patch_settings() whenever that key changes. Pattern mirrors
// apply_ltc_output_routing(): gather data under lock, then do engine ops
// outside the lock so ensure_device_routing() can safely acquire mutex_.
// ---------------------------------------------------------------------------
void ProjectState::apply_default_device_routing() {
    std::string device_name;
    std::vector<audio::CueId> non_override_cues;
    {
        std::lock_guard lock{mutex_};
        if (document_.contains("settings") && document_["settings"].is_object()) {
            const auto& s = document_["settings"];
            if (s.contains("defaultOutputDevice") && s["defaultOutputDevice"].is_string())
                device_name = s["defaultOutputDevice"].get<std::string>();
        }
        if (!device_name.empty()) {
            for_each_item(document_,
                [&](json& item, const std::string&) {
                    const std::string uuid = item.value("uuid", std::string{});
                    if (uuid.empty()) return;
                    // Skip items with a per-item device override.
                    if (item.contains("deviceOverride") &&
                        item["deviceOverride"].is_string() &&
                        !item["deviceOverride"].get<std::string>().empty()) return;
                    auto it = item_uuid_to_cue_.find(uuid);
                    if (it != item_uuid_to_cue_.end())
                        non_override_cues.push_back(it->second);
                });
        }
    }
    if (device_name.empty() || non_override_cues.empty()) return;

    const auto mixer = ensure_device_routing(device_name);
    if (mixer.empty()) return;

    for (const auto& cue_id : non_override_cues)
        route_cue_to_mixer(cue_id, mixer);

    // route_cue_to_mixer() clears every source route (incl. the LTC synthetic
    // channel), so re-establish LTC output routing for any LTC-enabled cues we
    // just re-pinned to the default device.
    apply_ltc_output_routing();

    Logger::info("apply_default_device_routing: routed {} cue(s) to '{}'",
                 non_override_cues.size(), device_name);
}

// ---------------------------------------------------------------------------
// Introspection
// ---------------------------------------------------------------------------
std::vector<CueMeta> ProjectState::list_cues() const {
    std::lock_guard lock{mutex_};
    std::vector<CueMeta> out;
    out.reserve(cues_.size());
    for (auto& [_, c] : cues_) out.push_back(c);
    return out;
}

std::optional<CueMeta> ProjectState::find_cue(const audio::CueId& id) const {
    std::lock_guard lock{mutex_};
    auto it = cues_.find(id.value);
    if (it == cues_.end()) return std::nullopt;
    return it->second;
}

std::vector<MixerChannelMeta> ProjectState::list_mixer_channels() const {
    std::lock_guard lock{mutex_};
    std::vector<MixerChannelMeta> out;
    out.reserve(mixers_.size());
    for (auto& [_, m] : mixers_) out.push_back(m);
    return out;
}

std::filesystem::path ProjectState::media_root() const {
    std::lock_guard lock{mutex_};
    return media_root_;
}

void ProjectState::set_media_root(std::filesystem::path p) {
    std::lock_guard lock{mutex_};
    media_root_ = std::move(p);
}

void ProjectState::update_media_root_from_folder_locked() {
    // The project folder is the single source of truth for where media lives.
    // Anchoring media_root_ to "<folderPath>/media" is what makes uploads and
    // server-side copies land inside the project folder (portable) instead of
    // the server's working directory — the old default that left imports
    // stranded where playback couldn't find them (PLAY: ?).
    const std::string folder = document_.value("folderPath", std::string{});
    if (folder.empty()) return;
    media_root_ = util::utf8_to_path(folder) / "media";
}

void ProjectState::reanchor_folder_path_locked() {
    // No file yet — a new project that has been given a folder but not written.
    // The client's folderPath is all there is, so leave it alone.
    if (project_file_path_.empty() || !project_file_path_.has_parent_path()) {
        update_media_root_from_folder_locked();
        return;
    }
    document_["folderPath"] = util::path_to_utf8(project_file_path_.parent_path());
    update_media_root_from_folder_locked();
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------
json ProjectState::to_json() const {
    std::lock_guard lock{mutex_};
    json j;
    j["schema_version"] = 2;
    j["project_name"]   = project_name_;
    j["media_root"]     = util::path_to_utf8(media_root_);

    json cues_arr = json::array();
    for (auto& [_, c] : cues_) cues_arr.push_back(c);
    j["cues"] = std::move(cues_arr);

    json mixers_arr = json::array();
    for (auto& [_, m] : mixers_) mixers_arr.push_back(m);
    j["mixer_channels"] = std::move(mixers_arr);

    j["item_routes"]    = item_routes_;
    j["mixer_routes"]   = mixer_routes_;
    j["master_assignments"] = master_assignments_;
    return j;
}

bool ProjectState::save(const std::filesystem::path& path) const {
    // Persist the full client-shaped document — this is what the Electron
    // client expects to read back. Server-only tables (mixer routing,
    // engine state) live on the side and don't get written to disk here;
    // they're rebuilt from the document on next load.
    try {
        json doc;
        {
            std::lock_guard lock{mutex_};
            doc = document_;
            doc["lastModified"] = now_iso();
            // Events moved the show's state, not the show: what they changed
            // is saved as the operator left it (see patch_bus_from_event).
            if (!event_bus_overrides_.empty() && doc.contains("buses") && doc["buses"].is_array()) {
                for (auto& b : doc["buses"]) {
                    if (!b.is_object()) continue;
                    const auto it = event_bus_overrides_.find(b.value("id", std::string{}));
                    if (it == event_bus_overrides_.end()) continue;
                    for (const auto& [at, value] : it->second) {
                        const json::json_pointer ptr{at};
                        if (value) b[ptr] = *value;
                        else if (b.contains(ptr)) b[ptr.parent_pointer()].erase(ptr.back());
                    }
                }
            }
            // Settings an event changed are saved as the operator left them
            // (F-22), as bus changes are.
            if (!event_settings_overrides_.empty() && doc.contains("settings") &&
                doc["settings"].is_object()) {
                for (const auto& [key, value] : event_settings_overrides_) {
                    if (value) doc["settings"][key] = *value;
                    else doc["settings"].erase(key);
                }
            }
        }
        // Credentials go to disk sealed with this machine's key (F-23), on
        // the copy and outside mutex_: reading a key file a scanner holds
        // must never hold up GO (R2-03). Without a key they are left out.
        secrets::ensure_key(/*create=*/false);   // seal() makes one only if a secret needs it
        if (const int n = seal_secrets(doc))
            Logger::error("Save: {} credential(s) could not be sealed (no usable key file) and were "
                          "left out of the show file; the connections will ask for them when it "
                          "is next opened", n);
        // The folder we are saving INTO is the project folder, whatever the
        // in-memory document says — the same rule load() applies in reverse.
        // relativize_media_paths() measures against this, so on a Save As the
        // media that stayed behind is correctly seen as outside the new folder
        // and keeps its absolute path instead of being rewritten to a
        // "media/..." that would not exist there.
        if (path.has_parent_path())
            doc["folderPath"] = util::path_to_utf8(path.parent_path());

        // Persist media as relative paths whenever it lives in the project
        // folder, so the saved file stays portable across moves. Covers items
        // imported this session (which carry an absolute mediaServerPath).
        relativize_media_paths(doc);

        // ...and then the folder itself goes. It is an absolute path on THIS
        // machine, and a show file has no business naming one: mail the project
        // to a colleague, unzip a .lpa anywhere, or just move the folder, and
        // the stored value is wrong while the file's own location is right.
        // load() has always overwritten it on the way in for exactly that
        // reason, so nothing reads what we were writing here.
        doc.erase("folderPath");

        // ...and so do the four values that belong to the PERSON (U4). A
        // document is a thing you mail to a colleague, and every one of these
        // travelled with it: opening someone else's show changed your colours
        // and silently reassigned your transport keys. They live in a user
        // profile now (user_prefs.hpp) or, with no accounts configured, in the
        // client's own machine store.
        //
        // Dropping them here rather than merely ignoring them on read is the
        // half that makes R1 true — leaving a stale copy in the file would
        // give every one of these two writers again the moment anything else
        // learned to read it. A 2.4 file still opens: load() reads these as
        // the seed for a profile that has none, which is the migration.
        //
        // cartSlotKeys deliberately STAYS. A cart wall is the show's layout,
        // not a personal preference — the slot that fires the door slam is a
        // property of this production, and it must be the same slot for
        // whoever is standing at the desk tonight.
        doc.erase("theme");
        doc.erase("playbackKeys");
        if (doc.contains("settings") && doc["settings"].is_object()) {
            doc["settings"].erase("meterMode");
            doc["settings"].erase("uiScrollToPlaying");
        }

        // Atomic write: serialise to a sibling temp file, verify the stream is
        // healthy, then rename it over the target. A write error, disk-full, or
        // crash therefore never truncates or corrupts the previous good file —
        // the documented "preserve previous state on failure" contract. 
        std::lock_guard save_lock{save_mutex_};
        std::filesystem::path tmp = path;
        tmp += ".tmp";
        {
            std::ofstream f{tmp, std::ios::binary | std::ios::trunc};
            if (!f) {
                Logger::error("ProjectState::save: cannot open '{}' for writing",
                              util::path_to_utf8(tmp));
                return false;
            }
            f << doc.dump(2);
            f.flush();
            f.close();
            if (!f.good()) {
                Logger::error("ProjectState::save: failed writing '{}' — "
                              "previous file left untouched",
                              util::path_to_utf8(tmp));
                std::error_code rm_ec;
                std::filesystem::remove(tmp, rm_ec);
                return false;
            }
        }

        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            Logger::error("ProjectState::save: rename '{}' -> '{}' failed: {} — "
                          "previous file left untouched",
                          util::path_to_utf8(tmp), util::path_to_utf8(path),
                          ec.message());
            std::error_code rm_ec;
            std::filesystem::remove(tmp, rm_ec);
            return false;
        }
        return true;
    } catch (const std::exception& ex) {
        Logger::error("ProjectState::save failed: {}", ex.what());
        return false;
    }
}

// ---------------------------------------------------------------------------
// Full-document accessors
// ---------------------------------------------------------------------------
namespace {
// Walk an items array (or a group's children) and decorate each audio
// item with its engine cueId. Recurses into groups. Caller holds the
// project mutex.
void annotate_items_with_cue_ids(
    json& arr,
    const std::unordered_map<std::string, audio::CueId>& item_uuid_to_cue) {
    if (!arr.is_array()) return;
    for (auto& it : arr) {
        if (!it.is_object()) continue;
        const std::string uuid = it.value("uuid", std::string{});
        if (it.value("type", std::string{}) == "audio") {
            auto found = item_uuid_to_cue.find(uuid);
            if (found != item_uuid_to_cue.end()) {
                it["cueId"] = found->second.value;
            }
        } else if (it.value("type", std::string{}) == "group" &&
                   it.contains("children")) {
            annotate_items_with_cue_ids(it["children"], item_uuid_to_cue);
        }
    }
}
} // namespace

json ProjectState::full_document() const {
    std::lock_guard lock{mutex_};
    json out = document_;
    if (out.contains("eventConnections")) out["eventConnections"] = connections_with_auth_locked();
    if (out.contains("items"))         annotate_items_with_cue_ids(out["items"],         item_uuid_to_cue_);
    if (out.contains("cartOnlyItems")) annotate_items_with_cue_ids(out["cartOnlyItems"], item_uuid_to_cue_);
    // Inject computed output-target levels so the client never needs to
    // hardcode platform loudness values.
    if (!out.contains("settings") || !out["settings"].is_object())
        out["settings"] = json::object();
    out["settings"]["outputTargetLevels"] = compute_output_target_levels(out["settings"]);

    // Attach a minimal "server" block so the client can read project file
    // path, available engine cues, etc. without a separate fetch.
    out["server"] = json{
        {"projectFilePath", util::path_to_utf8(project_file_path_)},
        {"mediaRoot",       util::path_to_utf8(media_root_)},
        {"audioLoading",    loading_audio_.load(std::memory_order_acquire)},
        {"audioLoaded",     load_progress_loaded_.load(std::memory_order_acquire)},
        {"audioTotal",      load_progress_total_.load(std::memory_order_acquire)},
    };
    return out;
}

json ProjectState::header_document() const {
    std::lock_guard lock{mutex_};
    // Cart-only items carry waveform data is already lazy, but the array
    // itself is small relative to the full playlist. We DO include it
    // because the cart slots reference these items and the workspace
    // can't paint cart buttons without them.
    json cart_only = document_.value("cartOnlyItems", json::array());
    annotate_items_with_cue_ids(cart_only, item_uuid_to_cue_);

    const auto& items = document_.value("items", json::array());
    const std::size_t item_count = items.is_array() ? items.size() : 0;

    // Inject computed output-target levels into the settings copy we send to the
    // client so it never has to hardcode platform loudness standards.
    json settings_out = document_.value("settings", json::object());
    settings_out["outputTargetLevels"] = compute_output_target_levels(settings_out);

    return json{
        {"name",         document_.value("name", "")},
        {"version",      document_.value("version", "")},
        {"showId",       document_.value("showId", "")},
        {"folderPath",   document_.value("folderPath", "")},
        {"createdAt",    document_.value("createdAt", "")},
        {"lastModified", read_last_modified(document_)},
        {"theme",        document_.value("theme",         json::object())},
        {"settings",     std::move(settings_out)},
        {"cartItems",    document_.value("cartItems",     json::array())},
        {"cartSlotKeys", document_.value("cartSlotKeys",  json::object())},
        {"playbackKeys", document_.value("playbackKeys",  json::object())},
        {"cartOnlyItems", std::move(cart_only)},
        {"eventConnections", connections_with_auth_locked()},
        {"playlistTabs", document_.value("playlistTabs", json::array())},
        {"cartPages",    document_.value("cartPages",    json::array())},
        {"cartPinnedKeys", document_.value("cartPinnedKeys", json::object())},
        {"tabLimits",    tabs::limits()},
        {"remote",       remote::clean(document_.value("remote", json::object()))},
        {"remoteLimits", remote::limits()},
        {"itemCount",    item_count},
        // The bus-schema version the loaded document is at. The client mirrors
        // it and hands it back on every whole-document save, which is how
        // replace_full_document() tells a round trip of this project from a
        // pre-bus project being pushed over the top of it (D11).
        {"busSchema",    document_.value("busSchema", kBusSchemaVersion)},
        // "Open" means a real project landed — either it has items or it
        // was loaded/saved from disk. A fresh server has a default name
        // "Untitled" but no file path and no items, so the welcome screen
        // should still show New/Open.
        {"hasOpenProject", item_count > 0 ||
                           !project_file_path_.empty()},
        {"server", json{
            {"projectFilePath", util::path_to_utf8(project_file_path_)},
            {"mediaRoot",       util::path_to_utf8(media_root_)},
            {"audioLoading",    loading_audio_.load(std::memory_order_acquire)},
            {"audioLoaded",     load_progress_loaded_.load(std::memory_order_acquire)},
            {"audioTotal",      load_progress_total_.load(std::memory_order_acquire)},
        }},
    };
}

json ProjectState::items_page(std::size_t offset, std::size_t limit) const {
    std::lock_guard lock{mutex_};
    const auto& items = document_.value("items", json::array());
    const std::size_t total = items.is_array() ? items.size() : 0;
    if (offset > total) offset = total;
    const std::size_t end = (limit > total - offset) ? total : offset + limit;

    json page = json::array();
    if (items.is_array()) {
        for (std::size_t i = offset; i < end; ++i) {
            page.push_back(items[i]);
        }
    }
    annotate_items_with_cue_ids(page, item_uuid_to_cue_);

    return json{
        {"offset", offset},
        {"limit",  limit},
        {"total",  total},
        {"items",  std::move(page)},
    };
}

namespace {

// The document's declared bus-schema version, 0 when it does not declare one.
int bus_schema_of(const json& doc) {
    if (!doc.contains("busSchema") || !doc["busSchema"].is_number()) return 0;
    return doc["busSchema"].get<int>();
}

}  // namespace

namespace {

// Whether `doc` is the show `current` is (R2-12). Every 2.6 show carries a
// showId; a document from a client that predates it (2.5) is the same show
// only with the same saved folder AND the same name. An unsaved show (no
// folder) is never "the same" as another unsaved one.
bool same_show_docs(const json& doc, const json& current) {
    const std::string a = json_get_or(doc, "showId", std::string{});
    const std::string b = json_get_or(current, "showId", std::string{});
    if (!a.empty() && !b.empty()) return a == b;
    if (bus_schema_of(doc) < 1) return false;
    const std::string fa = json_get_or(doc, "folderPath", std::string{});
    if (fa.empty() || fa != json_get_or(current, "folderPath", std::string{})) return false;
    return json_get_or(doc, "name", std::string{}) == json_get_or(current, "name", std::string{});
}

// Every cue's events as `stored` has them, by uuid: a principal that may not
// change what the show's cues send (an API token, R2-09) keeps them whatever
// its document says, and a cue it adds brings none.
void keep_stored_events(json& doc, const json& stored) {
    std::unordered_map<std::string, json> events;
    std::function<void(const json&)> index = [&](const json& arr) {
        if (!arr.is_array()) return;
        for (const auto& it : arr) {
            if (!it.is_object()) continue;
            const std::string uuid = json_get_or(it, "uuid", std::string{});
            if (!uuid.empty() && it.contains("events")) events[uuid] = it["events"];
            if (it.contains("children")) index(it["children"]);
        }
    };
    std::function<void(json&)> apply = [&](json& arr) {
        if (!arr.is_array()) return;
        for (auto& it : arr) {
            if (!it.is_object()) continue;
            const auto e = events.find(json_get_or(it, "uuid", std::string{}));
            if (e != events.end()) it["events"] = e->second;
            else it.erase("events");
            if (it.contains("children")) apply(it["children"]);
        }
    };
    for (const char* key : {"items", "cartOnlyItems"}) {
        if (stored.contains(key)) index(stored[key]);
    }
    for (const char* key : {"items", "cartOnlyItems"}) {
        if (doc.contains(key)) apply(doc[key]);
    }
}

}  // namespace

bool ProjectState::is_same_show(const json& doc) const {
    std::lock_guard lock{mutex_};
    return same_show_docs(doc, document_);
}

json ProjectState::item_events_for_token(const std::string& uuid) const {
    std::lock_guard lock{mutex_};
    json found;
    std::function<void(const json&)> walk = [&](const json& arr) {
        if (!arr.is_array() || !found.is_null()) return;
        for (const auto& it : arr) {
            if (!it.is_object()) continue;
            if (json_get_or(it, "uuid", std::string{}) == uuid) {
                found = it.contains("events") ? it["events"] : json::array();
                return;
            }
            if (it.contains("children")) walk(it["children"]);
        }
    };
    for (const char* key : {"items", "cartOnlyItems"})
        if (document_.contains(key)) walk(document_[key]);
    if (!found.is_null()) {
        json wrapped = json{{"events", found}};
        mask_secrets(wrapped, /*all_values=*/true);
        found = wrapped["events"];
    }
    return found;
}

bool ProjectState::replace_full_document(const json& doc_in, bool keep_live_parts,
                                         bool may_edit_connections) {
    if (!doc_in.is_object()) return false;
    // A sealed value in a request body is never opened (R2-02).
    json doc = doc_in;
    neutralise_sealed(doc);
    bool buses_unchanged = false;
    std::vector<std::string> upgrade_notes;
    {
        std::lock_guard lock{mutex_};
        // What the buses looked like before this document landed, so an
        // ordinary save can be told apart from a genuine project change.
        const json buses_before = document_.contains("buses") ? document_["buses"] : json{};
        // A document that does not mention buses is not asserting that there
        // are none — the client round-trips the project on every ordinary save
        // and does not carry the bus list, so taking absence literally wiped
        // every bus the moment anything else was edited. Buses are mutated
        // through their own endpoints; an absent key means "unchanged".
        //
        // But only for a document that says it comes from the bus era. A
        // round trip of a bus-era project declares `busSchema`; a pre-bus
        // project PUT over a loaded one does not, and must bring its own
        // routing rather than inherit the outgoing project's buses (D11).
        // Nothing is sniffed out of the content — the version is the signal.
        //
        // Any bus-era schema carries (D34: the rule is `>= 1`, not "the
        // current version") — a round trip from a client that has not yet
        // learned about roles still omits `buses` for the same reason.
        json carried_buses;
        if (!doc.contains("buses") && document_.contains("buses") &&
            bus_schema_of(doc) >= 1) {
            carried_buses = document_["buses"];
        }
        std::vector<std::pair<std::string, json>> carried;
        // Parts of the show that have their own endpoints: tabs and pages
        // (PUT /api/project/tabs), connections (PUT /api/events/connections),
        // cart keys (PUT /api/project/cart-keys). They are carried over from
        // the show already here, never from another one:
        //
        //   * when this same show comes back without them (a client that
        //     predates them must not wipe them on save; a client that knows
        //     them always sends them, [] when there are none), and
        //   * on an ordinary save (`keep_live_parts`), whatever the snapshot
        //     says: it is the saving client's copy, which can be older than
        //     what another client has set through those endpoints since
        //     (F-03, F-24). A wholesale replace (a new show, a client putting
        //     back a show the server forgot) takes the document's.
        //
        // "This same show" is the same showId; for a client that predates
        // showIds, the same saved folder and name (same_show_docs, R2-12).
        // Connections used to be carried into ANY document that left them
        // out, so a 2.5 client pushing another show inherited this one's
        // connections, credentials included (audit Q8).
        const bool same_show = same_show_docs(doc, document_);
        const json previous_connections = document_.value("eventConnections", json::array());
        if (same_show && !doc.contains("showId") && document_.contains("showId"))
            carried.emplace_back("showId", document_["showId"]);
        remember_event_secrets(document_, recent_event_secrets_);
        if (same_show) {
            for (const char* key : {"eventConnections", "playlistTabs", "cartPages",
                                    "cartPinnedKeys", "cartSlotKeys", "remote"}) {
                if (!document_.contains(key)) continue;
                // The Remote layout says what the show sends where, as the
                // connections and the cues' events do: a token keeps it (R2-09).
                const bool guarded = std::string_view{key} == "eventConnections" ||
                                     std::string_view{key} == "remote";
                const bool keep = keep_live_parts || !doc.contains(key) ||
                                  (!may_edit_connections && guarded);
                if (keep) carried.emplace_back(key, document_[key]);
            }
        }
        const json previous_doc = std::move(document_);
        document_ = std::move(doc);
        // A principal that may not change connections (an API token, F-30)
        // doesn't bring any into another show either, and doesn't change what
        // the show's cues send (R2-09).
        if (!may_edit_connections && !same_show) {
            document_.erase("eventConnections");
            document_.erase("remote");
        }
        if (!may_edit_connections) keep_stored_events(document_, previous_doc);
        if (!carried_buses.is_null()) document_["buses"] = std::move(carried_buses);
        for (auto& [key, value] : carried) document_[key] = std::move(value);
        if (document_.contains("eventConnections"))
            document_["eventConnections"] = clean_event_connections(document_["eventConnections"],
                                                                    previous_connections);
        if (document_.contains("remote")) document_["remote"] = remote::clean(document_["remote"]);
        // What a client sends back is what it was shown: masked secrets on its
        // HTTP events mean "as stored" (F-01), and only while their connection
        // still goes where it went. Sealed values sent by a client were turned
        // into masks above and are never opened here (R2-02).
        if (document_.contains("items"))
            restore_item_secrets(document_["items"], previous_doc, document_, &recent_event_secrets_);
        if (document_.contains("cartOnlyItems"))
            restore_item_secrets(document_["cartOnlyItems"], previous_doc, document_, &recent_event_secrets_);
        // A connection this document moved or dropped takes its events' own
        // credentials with it (R2-01), as through PUT /api/events/connections.
        if (same_show && may_edit_connections)
            mask_moved_event_secrets(document_, previous_connections,
                                     document_.value("eventConnections", json::array()));
        // What events changed belonged to the show that was here (a different
        // one's buses and settings must not be saved with its values).
        if (!same_show) {
            event_bus_overrides_.clear();
            event_settings_overrides_.clear();
            if (remote_levels_) remote_levels_->forget();
        }
        upgrade_notes = upgrade_document(document_);
        if (!same_show) connection_auth_.clear();
        refresh_connection_auth_locked(json{{"eventConnections",
                                             previous_doc.value("eventConnections", json::array())}});
        if (!document_.contains("settings")) {
            // No defaultOutputDevice — load_buses_locked() migrates that key
            // onto the master bus and erases it, so re-injecting it here would
            // resurrect the field the migration exists to remove.
            document_["settings"] = json{
                {"ltcOutput",           nullptr},
            };
        }
        // No default theme is injected any more (U4). Filling one in made
        // every loaded document look like it was carrying a colour scheme,
        // which meant legacy_user_prefs() always had something to hand a
        // profile — and a person's one chance to inherit their real theme from
        // a 2.4 file was spent seeding them the default instead.
        project_name_ = document_.value("name", std::string{"Untitled"});
        // A document that names its own folder is asserting where it lives, and
        // is believed: that is how a brand-new project arrives — pushed with
        // the folder the operator picked, before any file has been written to
        // it. Only when it names none do we fall back to the open file's
        // location, which is the one thing on this machine that cannot be
        // stale. (A document loaded from disk was corrected on the way in, so
        // by the time a client round-trips it the two already agree.)
        if (document_.value("folderPath", std::string{}).empty())
            reanchor_folder_path_locked();
        else
            update_media_root_from_folder_locked();
        // The incoming document carries its own buses. Without this, buses_
        // would still describe the outgoing document and every assignment in
        // the new one would resolve against stale definitions.
        load_buses_locked();
        write_buses_to_document_locked();
        // Nothing about the buses moved, and every one of them already has a
        // strip: there is nothing to rebuild.
        //
        // The client round-trips the whole project on every ordinary save, so
        // without this check a single property edit tore down every bus strip
        // and wired it up again — re-opening audio devices, dropping the audio
        // running through those buses for the length of the rebuild, and
        // logging a full materialise each time. Saving a project should not
        // interrupt what is playing through it.
        buses_unchanged = !buses_before.is_null() && buses_before == document_["buses"];
        if (buses_unchanged) {
            for (const auto& b : buses_) {
                const auto it = bus_routings_.find(b.id);
                if (it == bus_routings_.end() || it->second.mixer.empty()) {
                    buses_unchanged = false;
                    break;
                }
            }
        }
    }
    for (const auto& note : upgrade_notes) Logger::warn("Show upgrade: {}", note);
    // Rebuild the engine strips for the new document's buses. Outside the lock.
    //
    // Loud on purpose. This tears down every strip and wires it up again,
    // which reopens audio devices and drops whatever is playing through them —
    // so on an ordinary save it is a bug, not a step. If this line appears
    // while a show is running, the round trip through load_buses_locked() and
    // write_buses_to_document_locked() is not exact and something in the bus
    // JSON is changing shape on the way through.
    if (!buses_unchanged) {
        Logger::warn("replace_full_document: bus definitions changed shape — "
                     "rebuilding every strip. On an ordinary save this is a bug; "
                     "see BUS_ARCHITECTURE.md §0.7.");
        materialise_buses();
    }
    // Kick off the engine mirror asynchronously — matches load_from_json's
    // path so the PUT /api/project/document handler doesn't block on cue
    // decode for large projects. start_async_mirror() takes mutex_ itself,
    // so it must run after the lock above is released.
    start_async_mirror();
    // Route LTC channels to the LTC output (also acquires mutex_ internally).
    apply_ltc_output_routing();
    return true;
}

std::filesystem::path ProjectState::project_file_path() const {
    std::lock_guard lock{mutex_};
    return project_file_path_;
}
void ProjectState::set_project_file_path(std::filesystem::path p) {
    std::lock_guard lock{mutex_};
    project_file_path_ = std::move(p);
    // Learning where the file lives IS learning the project folder — the two
    // cannot disagree. Before this, a Save As adopted the new path but left
    // folderPath (and with it media_root_) pointing at the old folder, so the
    // next import landed in the project the operator had just saved away from.
    reanchor_folder_path_locked();
}

ProjectState::PlaybackSnapshot ProjectState::current_playback_snapshot() const {
    PlaybackSnapshot snap;
    std::lock_guard lock{mutex_};
    snap.project_file = util::path_to_utf8(project_file_path_);
    for (auto& [uuid, cue_id] : item_uuid_to_cue_) {
        auto* pi = engine_.find_cue(cue_id);
        if (!pi) continue;
        const auto st = pi->stats();
        if (st.transport == audio::TransportState::Playing ||
            st.transport == audio::TransportState::FadingIn) {
            snap.item_uuid    = uuid;
            snap.position_sec = st.playhead_seconds;
            break;
        }
    }
    return snap;
}

// ---------------------------------------------------------------------------
// Item CRUD — operates on the document_ tree and mirrors audio items to
// the engine.
// ---------------------------------------------------------------------------
audio::CueId ProjectState::add_item(const json& item_in, const std::string& parent_uuid,
                                    bool cart_only) {
    if (!item_in.is_object()) return {};
    const std::string uuid = item_in.value("uuid", std::string{});
    if (uuid.empty()) return {};

    audio::CueId result;
    {
        std::lock_guard lock{mutex_};
        // A pasted or duplicated item carries the masked secrets its client
        // was shown: put the stored values back (F-01).
        json item = item_in;
        neutralise_sealed(item);
        restore_item_secrets(item, document_, document_, &recent_event_secrets_);

        // Reject duplicates — the same UUID must not appear twice in the document.
        bool already_exists = false;
        for_each_item(document_, [&](json& it, const std::string&) {
            if (it.value("uuid", std::string{}) == uuid) already_exists = true;
        });
        if (already_exists) {
            Logger::warn("add_item: uuid '{}' already exists, ignoring duplicate", uuid);
            auto it = item_uuid_to_cue_.find(uuid);
            return it != item_uuid_to_cue_.end() ? it->second : audio::CueId{};
        }

        if (cart_only) {
            // Cart-bound cue: lives in the separate cartOnlyItems array so it
            // is mirrored to the engine (cart hotkeys can trigger it) without
            // ever appearing in the playlist tree.
            if (!document_.contains("cartOnlyItems") ||
                !document_["cartOnlyItems"].is_array()) {
                document_["cartOnlyItems"] = json::array();
            }
            document_["cartOnlyItems"].push_back(item);
        } else if (parent_uuid.empty()) {
            if (!document_.contains("items") || !document_["items"].is_array()) {
                document_["items"] = json::array();
            }
            document_["items"].push_back(item);
        } else {
            // Find the parent group and append.
            bool found = false;
            for_each_item(document_,
                [&](json& it, const std::string& /*parent*/) {
                    if (found) return;
                    if (it.value("uuid", std::string{}) == parent_uuid &&
                        it.value("type", std::string{}) == "group") {
                        if (!it.contains("children") || !it["children"].is_array()) {
                            it["children"] = json::array();
                        }
                        it["children"].push_back(item);
                        found = true;
                    }
                });
            if (!found) {
                Logger::warn("add_item: parent_uuid '{}' not found, appending to root",
                             parent_uuid);
                document_["items"].push_back(item);
            }
        }
        // Queue the audio load(s) for what we just inserted instead of decoding
        // inline: decoding while holding mutex_ meant adding one big or
        // network-mounted file stalled every other request for the whole
        // decode (#43), and so did merely finding it on a dead share (#21).
        // Walking the document (rather than just the new node) covers a
        // group's children too, and picks up any earlier item that still has
        // no cue.
        for_each_item(document_, [&](json& it, const std::string&) {
            if (it.value("type", std::string{}) != "audio") return;
            const std::string u = it.value("uuid", std::string{});
            if (u.empty()) return;
            if (item_uuid_to_cue_.find(u) != item_uuid_to_cue_.end()) return;
            begin_item_load_locked(u, it);
        });
        auto it = item_uuid_to_cue_.find(uuid);
        if (it != item_uuid_to_cue_.end()) result = it->second;
    }
    // Route any LTC-enabled items to the LTC output (after releasing mutex_).
    // The loader repeats this once the decode lands — this call covers items
    // that were already loaded.
    apply_ltc_output_routing();
    return result;
}

bool ProjectState::update_item(const std::string& uuid, const json& patch) {
    if (!patch.is_object()) return false;
    bool touched            = false;
    bool media_path_changed = false;
    bool ltc_changed        = false;
    bool bus_changed        = false;
    json* updated_item = nullptr;
    // Items whose routing this edit moves: the item itself, or — when a group's
    // assignment changes — every audio descendant that inherits from it.
    std::vector<std::string> rerouted;

    // Captured under mutex_, applied to the engine loop state and the sequencer
    // snapshot AFTER the lock is released — so out point / crossfade / stop-fade /
    // end-behaviour edits take effect on an already-playing cue without a replay,
    // mirroring how the engine's raw out-point already updates live.
    bool         have_seq_cue     = false;
    audio::CueId seq_cue;
    double       seq_in_point     = 0.0;
    double       seq_out_point    = 0.0;
    double       seq_crossfade    = 0.0;
    double       seq_stop_fade    = 0.0;
    double       seq_file_duration = 0.0;
    bool         seq_sn_enabled   = false;
    double       seq_sn_time      = 0.0;
    bool         seq_sn_fade_out  = false;
    double       seq_fade_out_dur = 1.0;
    double       seq_loop_xfade   = 0.0;
    double       seq_advance_delay = 0.0;
    std::string  seq_end_action;
    {
        std::lock_guard lock{mutex_};
        // An events edit can delete an event that Undo puts back a moment
        // later: what each held is remembered first (R2-19).
        const bool touches_events = patch.contains("events");
        if (touches_events) remember_event_secrets(document_, recent_event_secrets_);
        for_each_item(document_,
            [&](json& it, const std::string& /*parent*/) {
                if (it.value("uuid", std::string{}) != uuid) return;
                for (auto& [k, v] : patch.items()) {
                    if (k == "uuid") continue;
                    if (k == "mediaPath" || k == "mediaServerPath" ||
                        k == "mediaFileName") {
                        if (!it.contains(k) || it[k] != v)
                            media_path_changed = true;
                    }
                    if (k == "ltcEnabled" || k == "ltcStartTimecode" ||
                        k == "ltcFrameRate") {
                        if (!it.contains(k) || it[k] != v)
                            ltc_changed = true;
                    }
                    if (k == "busId") {
                        if (!it.contains(k) || it[k] != v) bus_changed = true;
                    }
                    if (k == "events" && v.is_array()) {
                        // Masked secrets mean "as stored" (F-01).
                        json item_events{{"events", v}};
                        neutralise_sealed(item_events);
                        restore_item_secrets(item_events, document_, document_, &recent_event_secrets_);
                        it[k] = item_events["events"];
                        continue;
                    }
                    it[k] = v;
                }
                touched = true;
                updated_item = &it;
            });
        if (touched && media_path_changed && updated_item &&
            updated_item->value("type", std::string{}) == "audio") {
            // The media file behind this item changed: retire the old cue and
            // queue a fresh load on the loader thread. Doing it inline meant
            // the decode ran under mutex_ and blocked every other request for
            // its duration (#43); finding the file did too, on a dead share (#21).
            auto old = item_uuid_to_cue_.find(uuid);
            if (old != item_uuid_to_cue_.end()) {
                engine_.unload_cue(old->second);
                cues_.erase(old->second.value);
                forget_primed_cue_locked(old->second);
                item_uuid_to_cue_.erase(old);
            }
            begin_item_load_locked(uuid, *updated_item);
        } else if (touched && media_path_changed) {
            // Media change on something that isn't a loadable audio item:
            // nothing to load, but a cue it had as audio has to go.
            unload_gone_cues_locked();
        } else if (touched && updated_item) {
            // Cheap path: apply audio-engine-visible properties to the
            // existing PlaybackItem without a full mirror walk.
            auto cit = item_uuid_to_cue_.find(uuid);
            if (cit != item_uuid_to_cue_.end()) {
                if (auto* cue = engine_.find_cue(cit->second)) {
                    const json& it = *updated_item;
                    if (it.contains("volume") && it["volume"].is_number()) {
                        const float lin = it["volume"].get<float>();
                        const float db  = (lin <= 0.0001f) ? -120.0f :
                                            20.0f * std::log10(lin);
                        ducks_.set_own_level(cit->second, db, audio::PlaybackItem::kDefaultGainRamp);
                    }
                    if (it.contains("playFade") && it["playFade"].is_number()) {
                        cue->set_fade_in(std::chrono::milliseconds{
                            static_cast<long long>(it["playFade"].get<double>() * 1000.0)});
                    }
                    apply_item_fade_outs(*cue, it);
                    apply_item_envelope(*cue, it);
                    if (it.contains("outPoint") && it["outPoint"].is_number()) {
                        cue->set_out_point_seconds(it["outPoint"].get<double>());
                    }
                    // LTC property update: configure the PlaybackItem in-place.
                    if (ltc_changed) {
                        const bool ltc_on = it.value("ltcEnabled", false);
                        const std::string tc_str = it.value("ltcStartTimecode",
                                                            std::string{"00:00:00:00"});
                        const int fps_idx = it.value("ltcFrameRate", 4);
                        cue->set_ltc_enabled(ltc_on);
                        if (ltc_on) {
                            const auto offset = parse_smpte_timecode_to_ns(tc_str, fps_idx);
                            cue->set_ltc_frame_rate(fps_index_to_rate(fps_idx));
                            cue->set_ltc_offset(offset);
                            auto cm_it = cues_.find(cit->second.value);
                            if (cm_it != cues_.end()) {
                                cm_it->second.ltc_enabled          = true;
                                cm_it->second.ltc_frame_rate_index = fps_idx;
                                cm_it->second.ltc_offset_ns        = offset;
                                cm_it->second.ltc_start_timecode   = tc_str;
                            }
                        } else {
                            auto cm_it = cues_.find(cit->second.value);
                            if (cm_it != cues_.end())
                                cm_it->second.ltc_enabled = false;
                        }
                    }
                }
            }
        }

        // Collect who this assignment moves. An item carries its own routing;
        // a group carries it for every descendant that doesn't override it, so
        // re-assigning a group has to move all of them. resolve_item_bus works
        // the inheritance out per item, so this only needs the candidates.
        if (touched && bus_changed && updated_item) {
            if (updated_item->value("type", std::string{}) == "group") {
                std::function<void(const json&)> walk = [&](const json& arr) {
                    if (!arr.is_array()) return;
                    for (const auto& child : arr) {
                        if (!child.is_object()) continue;
                        if (child.value("type", std::string{}) == "audio") {
                            const auto u = child.value("uuid", std::string{});
                            if (!u.empty()) rerouted.push_back(u);
                        } else if (child.value("type", std::string{}) == "group" &&
                                   child.contains("children")) {
                            walk(child["children"]);
                        }
                    }
                };
                if (updated_item->contains("children")) walk((*updated_item)["children"]);
            } else {
                rerouted.push_back(uuid);
            }
        }

        // Snapshot the sequencing-relevant fields so the playing cue's
        // auto-advance/crossfade/stop-fade/loop timing can be refreshed live
        // (done below, after releasing mutex_, to keep the existing lock order).
        if (touched && updated_item) {
            auto cit = item_uuid_to_cue_.find(uuid);
            if (cit != item_uuid_to_cue_.end()) {
                have_seq_cue  = true;
                seq_cue       = cit->second;
                const json& it = *updated_item;
                seq_in_point  = json_get_or(it, "inPoint",  0.0);
                seq_out_point = json_get_or(it, "outPoint", 0.0);
                seq_crossfade = json_get_or(it, "crossFade", 0.0);
                seq_stop_fade = json_get_or(it, "stopFade",  0.0);
                seq_sn_enabled   = json_get_or(it, "startNextEnabled", false);
                seq_sn_time      = json_get_or(it, "startNextTime",    0.0);
                seq_sn_fade_out  = json_get_or(it, "startNextFadeOut", false);
                seq_fade_out_dur = json_get_or(it, "fadeOutDuration",  1.0);
                seq_loop_xfade   = json_get_or(it, "loopCrossfade",    0.0);
                seq_advance_delay = std::max(0.0, json_get_or(it, "advanceDelay", 0.0));
                if (it.contains("endBehavior") && it["endBehavior"].is_object())
                    seq_end_action = json_get_or(it["endBehavior"], "action", std::string{});
                auto cm_it = cues_.find(cit->second.value);
                if (cm_it != cues_.end())
                    seq_file_duration = cm_it->second.duration_seconds;
            }
        }
    }

    // Live-apply loop + sequencer timing for an already-playing cue. The engine
    // out-point / fades were updated under the lock above; here we keep the
    // audio-thread loop state and the sequencer snapshot in sync so changes to
    // out point / crossfade / stop-fade / end-behaviour take effect immediately
    // (the sequencer loop only updates a matching entry, so this is a no-op when
    // the item isn't currently sequenced).
    if (have_seq_cue) {
        const bool looping = (seq_end_action == "loop");
        if (auto* pi = engine_.find_cue(seq_cue))
            pi->set_loop(looping, seq_in_point, seq_loop_xfade);
        const double effective_end = looping
            ? 0.0
            : ((seq_out_point > 0.0) ? seq_out_point : seq_file_duration);
        // Same arming rules as play_item: Start Next supersedes crossfade,
        // and neither applies to a looping cue.
        const bool sn_on = !looping && seq_sn_enabled && seq_sn_time > 0.0;
        std::lock_guard slock{sequencer_mutex_};
        for (auto& si : sequenced_items_) {
            if (si.uuid != uuid) continue;
            si.crossfade_sec = (looping || sn_on) ? 0.0 : seq_crossfade;
            si.advance_delay_sec = (looping || sn_on || si.crossfade_sec > 0.0)
                                       ? 0.0 : seq_advance_delay;
            si.end_action = seq_end_action;
            si.stop_fade_sec = looping ? 0.0 : seq_stop_fade;
            si.start_next_time     = sn_on ? seq_sn_time : 0.0;
            si.start_next_fade_sec = (sn_on && seq_sn_fade_out)
                                         ? seq_fade_out_dur : 0.0;
            si.effective_end = effective_end;
            break;
        }
    }

    // A bus assignment now takes effect on the cue immediately, rather than
    // waiting for the next time it happens to be fired. It re-establishes LTC
    // itself, so this runs before the LTC branch and makes it redundant.
    if (!rerouted.empty()) {
        reroute_items_to_buses(rerouted);
        Logger::info("update_item: '{}' bus changed — re-routed {} cue(s) live",
                     uuid, rerouted.size());
    }

    // Route (or re-route) the LTC channel after releasing mutex_ so
    // ensure_ltc_routing() can safely acquire it.
    if (touched && ltc_changed && rerouted.empty())
        apply_ltc_output_routing();

    // Events edited while the item plays take effect on this pass: markers
    // behind the playhead count as fired, the rest fire when reached.
    if (touched && patch.contains("events")) {
        // From the document, where masked credentials were put back: the
        // client's copy carries "••••••" in their place, and the sequencer
        // would send that (and flag the connection) for the rest of the play.
        json stored_events = json::array();
        {
            std::lock_guard lock{mutex_};
            for_each_item(document_, [&](json& it, const std::string&) {
                if (it.value("uuid", std::string{}) == uuid && it.contains("events"))
                    stored_events = it["events"];
            });
        }
        auto fresh = events::ItemEvent::parse_list(stored_events);
        std::string display_name;
        if (patch.contains("displayName") && patch["displayName"].is_string())
            display_name = patch["displayName"].get<std::string>();
        bool playing = false;
        {
            std::lock_guard slock{sequencer_mutex_};
            for (auto& si : sequenced_items_) {
                if (si.uuid != uuid) continue;
                const double from = si.last_pos >= 0.0 ? si.last_pos : 0.0;
                for (auto& ev : fresh)
                    if (ev.trigger == "time") ev.triggered = ev.time < from - 1e-3;
                si.events = std::move(fresh);
                if (!display_name.empty()) si.display_name = display_name;
                playing = true;
                break;
            }
        }
        // Whatever the old list had scheduled ahead is void; the next pass
        // schedules from the new one.
        if (playing) events_->cancel_item(uuid);
    }
    return touched;
}

bool ProjectState::remove_item(const std::string& uuid) {
    bool removed = false;
    bool was_next = false;   // the cue armed as Up Next went with it
    // Caller holds mutex_.
    const auto next_exists = [&] {
        bool found = false;
        if (!next_item_override_.empty())
            for_each_item(document_, [&](json& it, const std::string&) {
                found = found || it.value("uuid", std::string{}) == next_item_override_;
            });
        return found;
    };
    std::function<bool(json&)> erase_from;
    erase_from = [&](json& arr) -> bool {
        if (!arr.is_array()) return false;
        for (auto it = arr.begin(); it != arr.end(); ++it) {
            if (!it->is_object()) continue;
            if (it->value("uuid", std::string{}) == uuid) {
                arr.erase(it);
                return true;
            }
            if (it->value("type", std::string{}) == "group" &&
                it->contains("children")) {
                if (erase_from((*it)["children"])) return true;
            }
        }
        return false;
    };
    {
        std::lock_guard lock{mutex_};
        // Undo puts a deleted cue back with what its client was shown: its
        // events' own credentials are remembered for that (R2-19).
        remember_event_secrets(document_, recent_event_secrets_);
        was_next = next_exists();
        if (document_.contains("items")) {
            removed = erase_from(document_["items"]);
        }
        if (!removed && document_.contains("cartOnlyItems")) {
            removed = erase_from(document_["cartOnlyItems"]);
        }
        // Clean up cart bindings that reference this uuid.
        if (document_.contains("cartItems") && document_["cartItems"].is_array()) {
            auto& arr = document_["cartItems"];
            arr.erase(std::remove_if(arr.begin(), arr.end(),
                                     [&](const json& c){
                                         return c.value("itemUuid", std::string{}) == uuid;
                                     }),
                      arr.end());
        }
        if (removed) unload_gone_cues_locked();
        was_next = was_next && !next_exists();
    }
    // Left armed, GO would try to fire a cue that isn't there and do nothing.
    if (was_next) set_next_item_override("", /*manual=*/false);
    return removed;
}

bool ProjectState::reorder_items(const std::vector<std::string>& uuids,
                                 const std::string& parent_uuid) {
    std::lock_guard lock{mutex_};
    json* target = nullptr;
    if (parent_uuid.empty()) {
        if (document_.contains("items") && document_["items"].is_array()) {
            target = &document_["items"];
        }
    } else {
        for_each_item(document_,
            [&](json& it, const std::string& /*parent*/) {
                if (target) return;
                if (it.value("uuid", std::string{}) == parent_uuid &&
                    it.value("type", std::string{}) == "group" &&
                    it.contains("children") && it["children"].is_array()) {
                    target = &it["children"];
                }
            });
    }
    if (!target) return false;

    // Pull items out into a uuid → json map, then rebuild in the requested
    // order. Items whose uuid isn't in `uuids` are appended at the end so we
    // never lose data on a partial reorder.
    std::unordered_map<std::string, json> by_uuid;
    for (auto& it : *target) {
        if (it.is_object()) {
            by_uuid.emplace(it.value("uuid", std::string{}), std::move(it));
        }
    }
    json rebuilt = json::array();
    for (const auto& u : uuids) {
        auto found = by_uuid.find(u);
        if (found != by_uuid.end()) {
            rebuilt.push_back(std::move(found->second));
            by_uuid.erase(found);
        }
    }
    for (auto& [_, v] : by_uuid) rebuilt.push_back(std::move(v));
    *target = std::move(rebuilt);
    return true;
}

std::optional<std::filesystem::path>
ProjectState::resolve_item_path(const std::string& uuid) const {
    // What the item names, copied under the lock; the file is found after it
    // is released, since that stats the filesystem (#21).
    std::optional<json> ref;
    std::string folder;
    {
        std::lock_guard lock{mutex_};
        // Walk a copy-free view: we're const, so for_each_item takes a non-const
        // json — work around with a const_cast since we only read inside the
        // lambda. The lambda mutates nothing.
        json& doc_ref = const_cast<json&>(document_);
        folder = json_get_or(doc_ref, "folderPath", std::string{});
        for_each_item(doc_ref,
            [&](json& item, const std::string& /*parent*/) {
                if (ref) return;
                if (item.value("uuid", std::string{}) != uuid) return;
                ref = json{{"mediaPath", json_get_or(item, "mediaPath", std::string{})},
                           {"mediaServerPath", json_get_or(item, "mediaServerPath", std::string{})}};
            });
    }
    if (!ref) return std::nullopt;
    auto path = resolve_media_path(*ref, folder);
    if (path.empty()) return std::nullopt;
    return path;
}

std::optional<audio::CueId>
ProjectState::item_to_cue_id(const std::string& uuid) const {
    std::lock_guard lock{mutex_};
    auto it = item_uuid_to_cue_.find(uuid);
    if (it == item_uuid_to_cue_.end()) return std::nullopt;
    return it->second;
}

std::optional<std::string>
ProjectState::cue_to_item_uuid(const audio::CueId& id) const {
    std::lock_guard lock{mutex_};
    for (const auto& [uuid, cue_id] : item_uuid_to_cue_) {
        if (cue_id.value == id.value) return uuid;
    }
    return std::nullopt;
}

std::string ProjectState::resolve_next_item_locked(const std::string& current_uuid) const {
    // The lookup is read-only; we need a mutable json& to satisfy for_each_item
    // (which itself only reads). const_cast is safe here for the same reason
    // as in resolve_item_path().
    json& doc = const_cast<json&>(document_);

    // 1) Find the current item + its endBehavior.
    std::string end_action;
    std::string end_target_uuid;
    std::string parent_uuid;
    bool found = false;
    for_each_item(doc,
        [&](json& it, const std::string& parent) {
            if (found) return;
            if (it.value("uuid", std::string{}) != current_uuid) return;
            found = true;
            parent_uuid = parent;
            if (it.contains("endBehavior") && it["endBehavior"].is_object()) {
                const auto& eb = it["endBehavior"];
                end_action      = eb.value("action", std::string{"nothing"});
                end_target_uuid = eb.value("targetUuid", std::string{});
            }
        });
    if (!found) return {};

    if (end_action == "goto-item" && !end_target_uuid.empty()) {
        return end_target_uuid;
    }
    if (end_action == "loop" || end_action == "nothing" || end_action.empty()) {
        return {};   // either replay self or stop; nothing new to prime
    }
    if (end_action != "next") return {};

    // 2) "next" — return the sibling immediately following `current_uuid` in
    // the same level (top or inside a group). Look at the parent's children
    // array; if `current_uuid` is the last, fall back to nothing.
    auto find_next_in_array = [&](json& arr) -> std::string {
        if (!arr.is_array()) return {};
        for (std::size_t i = 0; i + 1 < arr.size(); ++i) {
            if (arr[i].is_object() &&
                arr[i].value("uuid", std::string{}) == current_uuid) {
                const auto& next = arr[i + 1];
                if (next.is_object()) return next.value("uuid", std::string{});
            }
        }
        return {};
    };

    if (parent_uuid.empty()) {
        // Top-level: the next cue in this tab's running order.
        return tabs::next_in_tab(doc, current_uuid).uuid;
    }

    // Inside a group — find the group, then look in its children.
    std::string result;
    for_each_item(doc,
        [&](json& it, const std::string& /*p*/) {
            if (!result.empty()) return;
            if (it.value("uuid", std::string{}) != parent_uuid) return;
            if (it.value("type", std::string{}) != "group") return;
            if (!it.contains("children")) return;
            result = find_next_in_array(it["children"]);
        });
    return result;
}

// Resolve an index path (array of child indices) to a uuid. Mirrors the
// client's findItemByIndex: start at the top-level `items`, and at each level
// descend into the selected item's `children` when it is a group.
std::string ProjectState::resolve_index_path_locked(const std::vector<int>& path) const {
    if (path.empty()) return {};
    if (!document_.contains("items") || !document_["items"].is_array()) return {};

    const json* arr     = &document_["items"];
    const json* current = nullptr;
    for (int idx : path) {
        if (!arr || !arr->is_array()) return {};
        if (idx < 0 || idx >= static_cast<int>(arr->size())) return {};
        current = &(*arr)[static_cast<std::size_t>(idx)];
        if (!current->is_object()) return {};
        if (current->value("type", std::string{}) == "group" &&
            current->contains("children") && (*current)["children"].is_array()) {
            arr = &(*current)["children"];
        } else {
            arr = nullptr;   // leaf — any remaining path components are invalid
        }
    }
    return current ? current->value("uuid", std::string{}) : std::string{};
}

std::string ProjectState::first_playable_item_uuid_locked() const {
    if (!document_.contains("items") || !document_["items"].is_array()) return {};
    std::string result;
    std::function<void(const json&)> walk = [&](const json& arr) {
        if (!result.empty() || !arr.is_array()) return;
        for (const auto& it : arr) {
            if (!result.empty()) return;
            if (!it.is_object()) continue;
            if (it.value("type", std::string{}) == "audio") {
                result = it.value("uuid", std::string{});
                return;
            }
            if (it.value("type", std::string{}) == "group" && it.contains("children"))
                walk(it["children"]);
        }
    };
    walk(document_["items"]);
    return result;
}

std::vector<std::string> ProjectState::flat_item_uuids_locked() const {
    std::vector<std::string> out;
    if (!document_.contains("items") || !document_["items"].is_array()) return out;
    std::function<void(const json&)> walk = [&](const json& arr) {
        if (!arr.is_array()) return;
        for (const auto& it : arr) {
            if (!it.is_object()) continue;
            const auto uuid = it.value("uuid", std::string{});
            if (!uuid.empty()) out.push_back(uuid);
            if (it.value("type", std::string{}) == "group" && it.contains("children"))
                walk(it["children"]);
        }
    };
    walk(document_["items"]);
    return out;
}

// Public thread-safe wrapper: resolve an index path to an item uuid.
std::string ProjectState::item_uuid_by_index(const std::vector<int>& path) const {
    std::lock_guard lock{mutex_};
    return resolve_index_path_locked(path);
}

// ---------------------------------------------------------------------------
// Item-level transport with ducking + in/out point semantics.
// ---------------------------------------------------------------------------
bool ProjectState::play_item(const std::string& uuid,
                             double fade_in_override_sec,
                             const audio::CueId& exclude_from_ducking) {
  // Guard the whole body: a malformed item field must never throw uncaught
  // into the network layer. 
  try {
    // If this item was added moments ago its decode may still be running on the
    // loader thread (#43). Wait for THAT item only — every other request stays
    // responsive — and bound the wait so a wedged network share can't hang the
    // caller. Returns immediately when nothing is pending, which is the norm.
    wait_for_item_load(uuid, std::chrono::seconds{20});

    // Snapshot everything we need under the lock, then release before
    // touching the engine (engine calls take their own locks).
    std::string  ducking_mode  = "stop-all";
    float        duck_level    = 0.2f;
    auto         duck_attack   = audio::PlaybackItem::kDefaultGainRamp;
    auto         duck_release  = audio::PlaybackItem::kDefaultGainRamp;
    bool         stops_use_item_fade = false;
    double       in_point      = 0.0;
    double       out_point     = 0.0;
    double       fade_out_dur  = 1.0;
    double       crossfade_sec = 0.0;
    double       stop_fade_sec = 0.0;
    double       loop_xfade_sec = 0.0;
    double       advance_delay_sec = 0.0;
    bool         start_next_enabled  = false;
    double       start_next_time     = 0.0;
    bool         start_next_fade_out = false;
    std::string  device_override;
    std::string  start_behavior_action;
    std::string  start_behavior_target_uuid;
    std::string  end_behavior_action;
    std::string  end_behavior_target_uuid;
    std::vector<int> end_behavior_target_index;
    audio::CueId target_cue;
    std::vector<audio::CueId> other_cues;

    std::vector<events::ItemEvent> events_snapshot;
    std::string display_name_snapshot;
    {
        std::lock_guard lock{mutex_};
        auto cue_it = item_uuid_to_cue_.find(uuid);
        if (cue_it == item_uuid_to_cue_.end()) return false;
        target_cue = cue_it->second;

        // Locate the item JSON to read its behavior fields.
        json* found = nullptr;
        json& doc = document_;
        std::function<void(json&)> walk;
        walk = [&](json& arr) {
            if (found || !arr.is_array()) return;
            for (auto& it : arr) {
                if (found) return;
                if (!it.is_object()) continue;
                if (it.value("uuid", std::string{}) == uuid) { found = &it; return; }
                if (it.value("type", std::string{}) == "group" &&
                    it.contains("children")) walk(it["children"]);
            }
        };
        if (doc.contains("items"))              walk(doc["items"]);
        if (!found && doc.contains("cartOnlyItems")) walk(doc["cartOnlyItems"]);
        if (doc.contains("settings") && doc["settings"].is_object())
            stops_use_item_fade = json_get_or(doc["settings"], "stopAllUsesItemFade", false);

        if (found) {
            in_point      = json_get_or(*found, "inPoint",         0.0);
            out_point     = json_get_or(*found, "outPoint",         0.0);
            fade_out_dur  = json_get_or(*found, "fadeOutDuration",  1.0);
            crossfade_sec = json_get_or(*found, "crossFade",        0.0);
            stop_fade_sec = json_get_or(*found, "stopFade",         0.0);
            loop_xfade_sec = json_get_or(*found, "loopCrossfade",   0.0);
            advance_delay_sec = std::max(0.0, json_get_or(*found, "advanceDelay", 0.0));
            start_next_enabled  = json_get_or(*found, "startNextEnabled",  false);
            start_next_time     = json_get_or(*found, "startNextTime",     0.0);
            start_next_fade_out = json_get_or(*found, "startNextFadeOut",  false);
            if (found->contains("duckingBehavior") &&
                (*found)["duckingBehavior"].is_object()) {
                const auto& dk = (*found)["duckingBehavior"];
                ducking_mode = dk.value("mode",      std::string{"stop-all"});
                duck_level   = dk.value("duckLevel", 0.2f);
                duck_attack  = duck_ramp(dk, "duckFadeIn");
                duck_release = duck_ramp(dk, "duckFadeOut");
            }
            if (found->contains("deviceOverride") &&
                (*found)["deviceOverride"].is_string()) {
                device_override = (*found)["deviceOverride"].get<std::string>();
            }
            if (found->contains("startBehavior") &&
                (*found)["startBehavior"].is_object()) {
                const auto& sb = (*found)["startBehavior"];
                start_behavior_action      = sb.value("action",     std::string{});
                start_behavior_target_uuid = sb.value("targetUuid", std::string{});
            }
            if (found->contains("endBehavior") &&
                (*found)["endBehavior"].is_object()) {
                const auto& eb = (*found)["endBehavior"];
                end_behavior_action      = eb.value("action",     std::string{});
                end_behavior_target_uuid = eb.value("targetUuid", std::string{});
                if (eb.contains("targetIndex") && eb["targetIndex"].is_array()) {
                    for (const auto& v : eb["targetIndex"]) {
                        if (v.is_number_integer())
                            end_behavior_target_index.push_back(v.get<int>());
                    }
                }
            }
            // Snapshot the item's events for the sequencer to fire (#84).
            if (found->contains("events"))
                events_snapshot = events::ItemEvent::parse_list((*found)["events"]);
            display_name_snapshot = found->value("displayName", std::string{});
        }

        // Collect every cue id except this one.
        for (auto& [_, c] : cues_) {
            if (c.id == target_cue) continue;
            other_cues.push_back(c.id);
        }
    }

    DuckLedger::Token duck_token = 0;

    // Apply ducking to other cues before triggering the new one.
    if (ducking_mode == "stop-all") {
        const auto fade_ms = std::chrono::milliseconds{
            static_cast<long long>(std::max(fade_out_dur, 0.0) * 1000.0)};
        for (auto& cid : other_cues) {
            // Crossfade: don't touch the outgoing cue — the sequencer already
            // started its engine-owned fade-out. Stopping it here would (since
            // it's FadingOut) route through stop_now() and hard-cut it.
            if (!exclude_from_ducking.empty() && cid == exclude_from_ducking) continue;
            auto* pi = engine_.find_cue(cid);
            if (!pi) continue;
            // #85: with stopAllUsesItemFade each cue leaves over its own Stop
            // button fade (a cue with none still takes the incoming cue's).
            if (stops_use_item_fade && pi->stop_fade().count() > 0) pi->stop();
            else                                                    pi->stop(fade_ms);
        }
        // Any ducker among them has gone, and this cue may be one it was
        // holding down: back to its own level before it starts.
        ducks_.release_all();
    } else if (ducking_mode == "duck-others") {
        const float lin = std::clamp(duck_level, 0.0f, 1.0f);
        const float db  = (lin <= 0.0001f) ? -120.0f : 20.0f * std::log10(lin);
        ducks_.free(target_cue);
        duck_token = ducks_.next_token();
        for (auto& cid : other_cues) {
            if (!exclude_from_ducking.empty() && cid == exclude_from_ducking) continue;
            ducks_.duck(duck_token, cid, db, duck_attack, duck_release);
        }
    }
    // "no-ducking" → do nothing.

    // Bus assignment is the whole of an item's routing. Everything resolves to
    // a bus — the master bus when nothing along the chain says otherwise — and the bus
    // decides where the audio goes. Where a project used to name an output
    // device, that is now the master bus's output, set on load.
    audio::MixerChannelId bus_mixer;
    {
        std::lock_guard lock{mutex_};
        bus_mixer = mixer_for_bus(resolve_item_bus(uuid));
    }
    if (!bus_mixer.empty()) {
        route_cue_to_mixer(target_cue, bus_mixer);
    } else if (!device_override.empty()) {
        const auto mixer = ensure_device_routing(device_override);
        if (!mixer.empty()) {
            route_cue_to_mixer(target_cue, mixer);
        } else {
            engine_.ensure_default_routing();
        }
    } else {
        // No per-item override: honour the project's default output device if
        // one is set, otherwise fall back to the engine's Main → platform-
        // default routing. Without this, a project that selected a non-default
        // output device was ignored at play time, because ensure_default_-
        // routing() re-pinned the cue to Main (the OS default device). (#30)
        std::string default_device;
        {
            std::lock_guard lock{mutex_};
            if (document_.contains("settings") && document_["settings"].is_object()) {
                const auto& s = document_["settings"];
                if (s.contains("defaultOutputDevice") && s["defaultOutputDevice"].is_string())
                    default_device = s["defaultOutputDevice"].get<std::string>();
            }
        }
        audio::MixerChannelId default_mixer;
        if (!default_device.empty()) default_mixer = ensure_device_routing(default_device);
        if (!default_mixer.empty()) {
            // route_cue_to_mixer() clears every prior route (incl. Main) first,
            // so the cue plays ONLY on the selected device.
            route_cue_to_mixer(target_cue, default_mixer);
        } else {
            // Drop any stale per-device override routes, then Main-route.
            engine_.unroute_item_from_all_mixers(target_cue);
            engine_.ensure_default_routing();
        }
    }

    // Re-establish LTC output routing after any audio routing changes above
    // may have disrupted it (unrouting all channels clears LTC routes too).
    apply_ltc_output_routing();

    // Look up file duration for sequencer scheduling (from CueMeta).
    double file_duration = 0.0;
    {
        std::lock_guard lock{mutex_};
        auto cm_it = cues_.find(target_cue.value);
        if (cm_it != cues_.end()) file_duration = cm_it->second.duration_seconds;
    }

    // Pressing a cue that is already sounding doesn't start it again
    // (PlaybackItem::play returns early), so it doesn't move it in the firing
    // order either: GO, Up Next and Stop Current ask who was fired when (R2-08).
    bool already_sounding = false;
    // Prime the target around the configured in-point.
    if (auto* pi = engine_.find_cue(target_cue)) {
        const auto was = pi->stats().transport;
        already_sounding = was == audio::TransportState::Playing ||
                           was == audio::TransportState::FadingIn;
        pi->set_out_point_seconds(out_point > 0.0 ? out_point : 0.0);
        // Configure engine-level seamless looping based on endBehavior. Doing
        // the loop inside the audio thread (decoder seek + playhead reset on
        // EOF/out-point) avoids the Stopped→Playing flap that the broadcast
        // thread used to observe between the natural-end and the sequencer's
        // re-trigger — that flap caused the client UI to drop the cue from
        // "currently playing" and grey out its stop button mid-loop.
        pi->set_loop(end_behavior_action == "loop", in_point, loop_xfade_sec);
        pi->prime(audio::kPrimeSeconds, in_point);

        // Crossfade-in: fade the incoming cue up over the crossfade window
        // instead of using its own play-fade. play() captures the fade
        // duration synchronously inside start_fade(), so restoring the stored
        // value immediately after doesn't disturb the in-flight fade.
        const bool override_fade = fade_in_override_sec >= 0.0;
        const auto saved_fade_in = pi->desc().fade_in_duration;
        if (override_fade) {
            pi->set_fade_in(std::chrono::milliseconds{
                static_cast<long long>(fade_in_override_sec * 1000.0)});
        }
        pi->play();
        if (override_fade) pi->set_fade_in(saved_fade_in);
    } else {
        engine_.play(target_cue);  // logs the "no cue" warning path
    }

    // Stamp the item with a monotonic trigger sequence. Control surfaces read
    // this back from the state summary to answer "what did the operator fire
    // LAST?" — with several cues on air (a bed under a stinger, say), document
    // order is the wrong answer for a "currently playing" display.
    if (!already_sounding) {
        std::lock_guard lock{mutex_};
        item_trigger_seq_[uuid] = ++trigger_seq_counter_;
    }

    // Register with the sequencer so it can handle end-behaviour, crossfade,
    // and stop-fade autonomously — even when the client is disconnected.
    std::vector<EventFire> start_fires;
    {
        const bool looping = (end_behavior_action == "loop");
        // A looping cue plays forever (the audio thread seeks back to the
        // in-point on EOF/out-point). It must NOT arm the timing-based
        // auto-advance: otherwise, as the playhead nears effective_end, the
        // sequencer's crossfade/stop-fade triggers would fire and start the
        // *next* item — which is exactly the "loop behaves like play-next" bug.
        // effective_end = 0 disables all timing triggers while still letting
        // events fire (they're checked before the effective_end gate).
        const double effective_end = looping
            ? 0.0
            : ((out_point > 0.0) ? out_point : file_duration);
        // Start Next supersedes crossfade — both would start the next item,
        // so arming them together would double-trigger it.
        const bool start_next_on =
            !looping && start_next_enabled && start_next_time > 0.0;
        SequencedItem si;
        si.uuid          = uuid;
        si.cue_id        = target_cue;
        si.run_tab       = t_run_tab;
        si.crossfade_sec = (looping || start_next_on) ? 0.0 : crossfade_sec;
        si.advance_delay_sec = (looping || start_next_on || si.crossfade_sec > 0.0)
                                   ? 0.0 : advance_delay_sec;
        si.stop_fade_sec = looping ? 0.0 : stop_fade_sec;
        si.start_next_time     = start_next_on ? start_next_time : 0.0;
        si.start_next_fade_sec = (start_next_on && start_next_fade_out)
                                     ? fade_out_dur : 0.0;
        si.effective_end = effective_end;
        si.end_action        = end_behavior_action;
        si.goto_target_uuid  = end_behavior_target_uuid;
        si.goto_target_index = end_behavior_target_index;
        si.duck_token    = duck_token;
        si.display_name  = display_name_snapshot;
        si.events        = std::move(events_snapshot);
        si.marker_chain  = events::inherited_marker_chain();
        // Markers before where playback starts belong to a part of the file
        // that won't play this pass.
        for (auto& ev : si.events)
            if (ev.trigger == "time" && ev.time < in_point - 1e-3) ev.triggered = true;
        collect_event_fires(si, "start", start_fires);

        // A re-play drops markers the previous pass had scheduled ahead.
        events_->cancel_item(uuid);

        std::lock_guard slock{sequencer_mutex_};
        // Remove any prior sequencer entry for this item (re-play case). What
        // it ducked, this play has taken over by now.
        for (const auto& x : sequenced_items_)
            if (x.uuid == uuid) ducks_.release(x.duck_token);
        sequenced_items_.erase(
            std::remove_if(sequenced_items_.begin(), sequenced_items_.end(),
                           [&](const SequencedItem& x){ return x.uuid == uuid; }),
            sequenced_items_.end());
        sequenced_items_.push_back(std::move(si));
    }
    dispatch_event_fires(std::move(start_fires));

    // Best-effort: warm the *next* cue so the first read is glitch-free.
    std::string next_uuid;
    {
        std::lock_guard lock{mutex_};
        next_uuid = resolve_next_item_locked(uuid);
    }
    if (!next_uuid.empty()) {
        std::optional<audio::CueId> next_cue;
        {
            std::lock_guard lock{mutex_};
            auto it = item_uuid_to_cue_.find(next_uuid);
            if (it != item_uuid_to_cue_.end()) next_cue = it->second;
        }
        // Owns its reference: this thread is detached, so it can outlive both
        // the cue's place in the engine and this ProjectState.
        if (auto next_item = next_cue ? engine_.find_cue_shared(*next_cue) : nullptr) {
            std::thread([item = std::move(next_item)]() {
                try { item->prime(); }
                catch (const std::exception& e) {
                    Logger::warn("priming the next cue failed: {}", e.what());
                }
            }).detach();
        }
    }

    // Playback just moved somewhere the server's own guess didn't predict, so
    // drop a stale auto-arming — the clients then fall back to the "Up Next"
    // derived from what is actually on air (e.g. the group child that follows
    // the one we just started) instead of showing the item armed before the
    // operator jumped. An arming the OPERATOR made is left alone: they chose it
    // deliberately and GO must still honour it.
    // Cart-only items are excluded: firing an SFX pad is not "moving the
    // playlist", and blanking the arming there would leave GO with nothing to
    // fire until the next cue ended.
    {
        bool stale = false;
        {
            std::lock_guard lock{mutex_};
            if (!next_item_override_.empty() &&
                !next_item_override_manual_ &&
                next_item_override_ != uuid) {
                std::function<bool(const json&)> in_playlist = [&](const json& arr) -> bool {
                    if (!arr.is_array()) return false;
                    for (const auto& it : arr) {
                        if (!it.is_object()) continue;
                        if (it.value("uuid", std::string{}) == uuid) return true;
                        if (it.value("type", std::string{}) == "group" &&
                            it.contains("children") && in_playlist(it["children"])) return true;
                    }
                    return false;
                };
                stale = document_.contains("items") && in_playlist(document_["items"]);
            }
        }
        if (stale) set_next_item_override("", /*manual=*/false);
    }

    // Handle start-behaviour immediately.
    if (start_behavior_action == "stop" && !start_behavior_target_uuid.empty()) {
        stop_item(start_behavior_target_uuid);
    } else if (start_behavior_action == "play" && !start_behavior_target_uuid.empty()) {
        // A starts B starts A would recurse until the stack ran out. The cues
        // on this thread's chain are already starting, so a link back to one
        // of them is where the chain ends.
        static thread_local std::vector<std::string> starting;
        if (std::find(starting.begin(), starting.end(), start_behavior_target_uuid) !=
                starting.end() || start_behavior_target_uuid == uuid) {
            Logger::warn("play '{}': start behaviour would loop back to '{}'; ignoring it",
                         uuid, start_behavior_target_uuid);
        } else {
            starting.push_back(uuid);
            struct PopOnExit {
                std::vector<std::string>& list;
                ~PopOnExit() { list.pop_back(); }
            } pop{starting};
            play_item(start_behavior_target_uuid);
        }
    }

    return true;
  } catch (const std::exception& e) {
    Logger::error("ProjectState::play_item('{}') failed: {}", uuid, e.what());
    return false;
  }
}

bool ProjectState::stop_item(const std::string& uuid, std::optional<long long> fade_ms) {
    // A cart bound to a tab stops that tab's run (F-17): whatever of the tab
    // is on air, every cue the run has advanced into (a `continue` tab runs on
    // into the next one), and an advance still waiting out a "wait before
    // next" gap, which would otherwise start the next cue after the stop.
    if (tabs::is_tab_target(uuid)) {
        const std::string tab_id = tabs::tab_id_of_target(uuid);
        std::vector<std::string> targets;
        {
            std::lock_guard lock{mutex_};
            targets = tabs::audio_uuids_in_tab(document_, tab_id);
        }
        const std::unordered_set<std::string> on_tab(targets.begin(), targets.end());
        bool cancelled = false;
        std::string still_waiting;
        long long   still_waiting_ms = 0;
        {
            std::lock_guard slock{sequencer_mutex_};
            for (const auto& si : sequenced_items_) {
                if (si.run_tab == tab_id && !on_tab.count(si.uuid)) targets.push_back(si.uuid);
            }
            const auto before = delayed_advances_.size();
            delayed_advances_.erase(
                std::remove_if(delayed_advances_.begin(), delayed_advances_.end(),
                               [&](const DelayedAdvance& d) {
                                   return d.item.run_tab == tab_id || on_tab.count(d.item.uuid);
                               }),
                delayed_advances_.end());
            cancelled = delayed_advances_.size() != before;
            // Another run still waiting keeps its countdown (N-S5), as in
            // fire_due_advances.
            if (cancelled && !delayed_advances_.empty()) {
                const auto& next = delayed_advances_.front();
                still_waiting    = next.item.uuid;
                still_waiting_ms = std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                                       next.due - std::chrono::steady_clock::now()).count());
            }
        }
        if (cancelled) broadcast_advance_pending(still_waiting, still_waiting_ms);
        bool stopped = cancelled;
        for (const auto& u : targets) {
            if (item_on_air(u)) stopped = stop_item(u, fade_ms) || stopped;
        }
        return stopped;
    }

    audio::CueId cue;
    std::vector<std::string> group_members;
    {
        std::lock_guard lock{mutex_};
        auto it = item_uuid_to_cue_.find(uuid);
        if (it != item_uuid_to_cue_.end()) {
            cue = it->second;
        } else {
            // A group has no cue of its own. Stopping it stops whatever is
            // playing inside it, at any depth — which is also what ends its
            // run, since a manual stop fires no end behaviour.
            std::function<void(const json&)> collect = [&](const json& g) {
                if (!g.contains("children") || !g["children"].is_array()) return;
                for (const auto& c : g["children"]) {
                    if (!c.is_object()) continue;
                    if (c.value("type", std::string{}) == "group") collect(c);
                    else group_members.push_back(c.value("uuid", std::string{}));
                }
            };
            bool found = false;
            for_each_item(document_, [&](json& item, const std::string&) {
                if (found || item.value("uuid", std::string{}) != uuid) return;
                if (item.value("type", std::string{}) != "group") return;
                found = true;
                collect(item);
            });
            if (!found) return false;
        }
    }
    if (cue.empty()) {
        for (const auto& member : group_members)
            if (item_on_air(member)) stop_item(member, fade_ms);
        return true;
    }

    // Remove from sequencer and restore any ducked gains.
    std::vector<EventFire> end_fires;
    {
        std::lock_guard slock{sequencer_mutex_};
        auto it = std::find_if(sequenced_items_.begin(), sequenced_items_.end(),
                               [&](const SequencedItem& si){ return si.uuid == uuid; });
        if (it != sequenced_items_.end()) {
            ducks_.release(it->duck_token);
            if (!it->end_fired) collect_event_fires(*it, "end", end_fires);
            sequenced_items_.erase(it);
        }
    }
    events_->cancel_item(uuid);
    dispatch_event_fires(std::move(end_fires));

    if (fade_ms) engine_.stop(cue, std::chrono::milliseconds{std::max<long long>(0, *fade_ms)});
    else         engine_.stop(cue);

    // Server-authoritative "Up Next" arming: a manual stop of a cue with no end
    // behaviour advances the arming to the next sibling (but never wraps at the
    // end of the list — the operator is holding the show). (#28)
    arm_next_after_stop(uuid, /*was_manual=*/true);
    return true;
}

void ProjectState::stop_all_cues(std::optional<long long> fade_ms, bool panic, bool own_fades) {
    // Project-wide default fade for the Stop All button (default 1000 ms).
    long long setting_ms   = 1000;
    bool      fires_events = false;
    bool      item_fades   = false;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard lock{mutex_};
        if (document_.contains("settings") && document_["settings"].is_object()) {
            const auto& s = document_["settings"];
            if (s.contains("stopAllFadeMs") && s["stopAllFadeMs"].is_number())
                setting_ms = static_cast<long long>(s["stopAllFadeMs"].get<double>());
            if (s.contains("stopAllFiresEvents") && s["stopAllFiresEvents"].is_boolean())
                fires_events = s["stopAllFiresEvents"].get<bool>();
            if (s.contains("stopAllUsesItemFade") && s["stopAllUsesItemFade"].is_boolean())
                item_fades = s["stopAllUsesItemFade"].get<bool>();
        }
        // The double tap: Stop All again while the last one is still fading
        // out (the engine already cuts a fading cue on a second stop), or a
        // moment after an instant one. Whoever sent it, it is a panic.
        if (now < stop_all_tap_until_) panic = true;
    }
    long long resolved_ms = std::max<long long>(0, fade_ms.value_or(setting_ms));
    if (panic || own_fades) resolved_ms = 0;
    // #85: with stopAllUsesItemFade each cue fades over its own Stop button
    // fade instead, the Stop All fade covering only cues that have none. An
    // explicit fade from the caller still wins, and a panic is always a cut.
    const bool force = panic || (!own_fades && (fade_ms.has_value() || !item_fades));
    // The double-tap window lasts as long as the fades this Stop All starts:
    // with each cue on its own fade, that's the longest of them, so a second
    // press while a 10 s item fade is still running is the panic it looks
    // like (F-16).
    long long window_ms = resolved_ms;
    if (!force) {
        std::vector<audio::CueId> cues;
        {
            std::lock_guard lock{mutex_};
            for (const auto& [uuid, cue] : item_uuid_to_cue_) cues.push_back(cue);
        }
        for (const auto& cue : cues) {
            auto* pi = engine_.find_cue(cue);
            if (!pi) continue;
            // A paused cue is cut at once by a stop, so its fade starts nothing
            // a second press could be meant to catch (N-S11).
            const auto t = pi->stats().transport;
            if (t == audio::TransportState::Stopped || t == audio::TransportState::Paused) continue;
            const long long own = pi->stop_fade().count();
            window_ms = std::max(window_ms, own > 0 ? own : resolved_ms);
        }
    }
    {
        std::lock_guard lock{mutex_};
        stop_all_tap_until_ = now + std::chrono::milliseconds{window_ms} + kStopAllDoubleTap;
    }
    if (panic) Logger::info("PANIC: every cue stopped, every event killed");

    // A panic is a panic: nothing waiting out a "wait before next" may start
    // a cue after the operator has stopped everything.
    cancel_delayed_advances();
    // Nor may an event. Every cue playing now is Stop All's: its markers stop
    // (it still counts as running while it fades), and its end events fire
    // only when the show says so (stopAllFiresEvents), never on a panic, and
    // even then may not start or resume a cue. Flagged before the engine
    // stops, so no sequencer pass sees a stopped cue without the flag.
    {
        std::lock_guard slock{sequencer_mutex_};
        for (auto& si : sequenced_items_) {
            si.stopped_by_stop_all = true;
            if (panic || !fires_events) si.end_fired = true;   // "already fired": none will
        }
    }
    events_->cancel_all();
    if (panic) {
        // And everything already under way: jobs waiting on a lane, and the
        // fades events started, which stop where they are.
        events_->cancel_queued();
        events_->reset_plugins();
    }

    const auto fade = std::chrono::milliseconds{resolved_ms};
    bool stops_preview = true;
    audio::CueId preview;
    {
        std::lock_guard lock{mutex_};
        if (document_.contains("settings") && document_["settings"].is_object())
            stops_preview = document_["settings"].value("stopAllStopsPreview", true);
        preview = preview_cue_;
    }
    // Global fade always wins over any per-track fade-out (force_fade = true),
    // unless stopAllUsesItemFade says otherwise (see `force` above).
    // The audition is left out here either way: when it goes too it is faded
    // by stop_preview_if below, which is what also clears the preview state
    // and tells every client — the engine fade alone left the card stuck on
    // "previewing" (#60).
    engine_.stop_all(fade, /*force_fade=*/force, preview);
    ducks_.release_all();
    if (stops_preview && !preview.empty()) stop_preview_if(preview, fade);
}

void ProjectState::set_next_item_override(const std::string& uuid, bool manual) {
    std::function<void(const std::string&)> cb;
    {
        std::lock_guard lock{mutex_};
        // Re-arming the same uuid still needs to record the (possibly stronger)
        // provenance — an operator confirming the server's guess makes it
        // sticky — but must not re-broadcast.
        const bool same = (next_item_override_ == uuid);
        next_item_override_        = uuid;
        next_item_override_manual_ = uuid.empty() ? false : manual;
        if (same) return;
        cb = next_item_broadcaster_;
    }
    // Fan the change out to every connected client (server- or client-
    // initiated), outside the lock so the broadcast can't deadlock on mutex_.
    if (cb) cb(uuid);
}

void ProjectState::set_preview_stopped_broadcaster(std::function<void()> cb) {
    std::lock_guard lock{mutex_};
    preview_stopped_broadcaster_ = std::move(cb);
}

void ProjectState::set_next_item_broadcaster(std::function<void(const std::string&)> cb) {
    std::lock_guard lock{mutex_};
    next_item_broadcaster_ = std::move(cb);
}

std::string ProjectState::next_item_override() const {
    std::lock_guard lock{mutex_};
    return next_item_override_;
}

// ---------------------------------------------------------------------------
// Show-control surface: selection, Show Mode and locale. Server-owned so every
// client and control surface renders the same operator state. Each setter
// broadcasts outside the lock (the broadcaster re-enters the network layer,
// which must never happen while holding mutex_) and only when the value
// actually changed, so a client echoing a patch back can't loop.
// ---------------------------------------------------------------------------
void ProjectState::set_ui_state_broadcaster(std::function<void(const json&)> cb) {
    std::lock_guard lock{mutex_};
    ui_state_broadcaster_ = std::move(cb);
}

std::string ProjectState::selected_item_uuid() const {
    std::lock_guard lock{mutex_};
    return selected_item_uuid_;
}

bool ProjectState::set_selected_item(const std::string& uuid) {
    std::function<void(const json&)> cb;
    {
        std::lock_guard lock{mutex_};
        if (selected_item_uuid_ == uuid) return false;
        selected_item_uuid_ = uuid;
        cb = ui_state_broadcaster_;
    }
    if (cb) cb(json{{"type", "doc_patch"}, {"op", "selection_changed"}, {"itemUuid", uuid}});
    return true;
}

std::string ProjectState::step_selection(int delta,
                                         const std::vector<std::string>& anchor_candidates,
                                         const SelectionScope& scope) {
    std::string target;
    {
        std::lock_guard lock{mutex_};
        auto flat = flat_item_uuids_locked();
        if (flat.empty()) return {};

        // F-05: in a show with tabs, a step keeps to one tab unless the caller
        // asks for the whole show. The tab is the one the caller says it is
        // looking at, else the selected cue's, else the furthest playing
        // cue's, else the first. A desktop never moves its view to follow the
        // selection, so crossing tabs would land on a cue no one can see, and
        // a "Play selected" after it would fire that cue.
        if (!scope.whole_show) {
            if (const json* show_tabs = tabs::tab_list(document_)) {
                std::unordered_map<std::string, std::string> tab_of;   // uuid -> root tab
                for (const auto& root : document_["items"]) {
                    if (!root.is_object()) continue;
                    const std::string tab = tabs::root_tab_id(root, *show_tabs);
                    std::function<void(const json&)> mark = [&](const json& it) {
                        if (!it.is_object()) return;
                        tab_of[it.value("uuid", std::string{})] = tab;
                        if (it.value("type", std::string{}) == "group" && it.contains("children") &&
                            it["children"].is_array())
                            for (const auto& c : it["children"]) mark(c);
                    };
                    mark(root);
                }
                std::string tab;
                for (const auto& t : *show_tabs) {
                    if (!scope.tab_id.empty() && t.value("id", std::string{}) == scope.tab_id)
                        tab = scope.tab_id;
                }
                if (tab.empty()) {
                    if (auto f = tab_of.find(selected_item_uuid_); f != tab_of.end()) tab = f->second;
                }
                if (tab.empty()) {
                    std::size_t furthest = 0;
                    for (const auto& uuid : anchor_candidates) {
                        const auto at = std::find(flat.begin(), flat.end(), uuid);
                        if (at == flat.end()) continue;
                        const auto pos = static_cast<std::size_t>(std::distance(flat.begin(), at)) + 1;
                        if (pos > furthest) { furthest = pos; tab = tab_of[uuid]; }
                    }
                }
                if (tab.empty()) tab = (*show_tabs)[0].value("id", std::string{});
                flat.erase(std::remove_if(flat.begin(), flat.end(),
                                          [&](const std::string& u) { return tab_of[u] != tab; }),
                           flat.end());
                if (flat.empty()) return {};
            }
        }

        auto it = std::find(flat.begin(), flat.end(), selected_item_uuid_);
        bool have_position = !selected_item_uuid_.empty() && it != flat.end();

        // Nothing selected (or a selection that no longer exists — the item was
        // deleted by another client — or one on another tab). If the caller
        // handed us anchors — the items currently playing — step from the
        // furthest one down the playlist: an operator who has been firing cues
        // without touching the selection means "carry on from what I'm
        // hearing", not "jump back to the top of the show".
        if (!have_position && !anchor_candidates.empty()) {
            for (const auto& uuid : anchor_candidates) {
                auto anchor = std::find(flat.begin(), flat.end(), uuid);
                if (anchor == flat.end()) continue;
                if (!have_position || anchor > it) { it = anchor; have_position = true; }
            }
        }

        if (!have_position) {
            // No selection and nothing playing: start at the top.
            target = flat.front();
        } else {
            const auto idx = static_cast<long long>(std::distance(flat.begin(), it));
            const auto last = static_cast<long long>(flat.size()) - 1;
            // Clamp at both ends — the same "stop at the edge" behaviour as the
            // client's arrow keys, which call this too. Wrapping would risk a
            // blind operator holding a button and silently landing back at the
            // top of the show.
            target = flat[static_cast<std::size_t>(std::clamp(idx + delta, 0LL, last))];
        }
    }
    set_selected_item(target);
    return target;
}

bool ProjectState::show_mode() const {
    std::lock_guard lock{mutex_};
    return show_mode_;
}

void ProjectState::set_show_mode(bool enabled) {
    std::function<void(const json&)> cb;
    {
        std::lock_guard lock{mutex_};
        if (show_mode_ == enabled) return;
        show_mode_ = enabled;
        cb = ui_state_broadcaster_;
    }
    if (cb) cb(json{{"type", "doc_patch"}, {"op", "show_mode_changed"}, {"enabled", enabled}});
}

bool ProjectState::toggle_show_mode() {
    bool result;
    std::function<void(const json&)> cb;
    {
        std::lock_guard lock{mutex_};
        show_mode_ = !show_mode_;
        result = show_mode_;
        cb = ui_state_broadcaster_;
    }
    if (cb) cb(json{{"type", "doc_patch"}, {"op", "show_mode_changed"}, {"enabled", result}});
    return result;
}

std::string ProjectState::default_ui_locale() const {
    std::lock_guard lock{mutex_};
    return default_ui_locale_;
}

void ProjectState::set_default_ui_locale(const std::string& code) {
    std::lock_guard lock{mutex_};
    if (code.empty()) return;
    default_ui_locale_ = code;
}

// ---------------------------------------------------------------------------
// External-control surface (Bitfocus Companion, custom remotes).
// ---------------------------------------------------------------------------
static const char* transport_state_name(audio::TransportState t) {
    switch (t) {
        case audio::TransportState::Playing:   return "playing";
        case audio::TransportState::FadingIn:  return "fading_in";
        case audio::TransportState::FadingOut: return "fading_out";
        case audio::TransportState::Paused:    return "paused";
        default:                               return "stopped";
    }
}

json ProjectState::state_summary() const {
    // Doc-derived facts are snapshotted under mutex_ first; engine transport
    // is read afterwards (engine calls take their own locks) and the auto
    // "Up Next" derivation re-acquires mutex_ at the end. Never call into the
    // engine while holding mutex_ from here — play_item does the same dance.
    struct ItemFacts {
        std::string      name;
        std::string      color;            // "#RRGGBB" as authored in the client
        std::string      type;             // "audio" | "group" | "action"
        double           duration  = 0.0;  // full-file seconds (0 = unknown)
        double           in_point  = 0.0;
        double           out_point = 0.0;  // 0 = play to end
        std::vector<int> index;            // playlist index path; empty for cart-only items
    };
    std::unordered_map<std::string, ItemFacts> facts;
    // uuid → (cue, duration from decode metadata)
    std::vector<std::tuple<std::string, audio::CueId, double>> cue_pairs;
    std::string override_uuid;
    std::string selected_uuid;
    bool        show_mode_now = false;
    std::string locale_now;
    std::unordered_map<std::string, long long> trigger_seq;
    bool go_from_latest = false;
    json project_block;
    json cart_bindings = json::array();
    // Cart pages in tab order, and what a cart bound to a whole playlist tab
    // shows: the tab's name and colour, and the cues that make it "playing".
    json cart_pages = json::array();
    struct TabFacts {
        std::string              name;
        std::string              color;
        std::vector<std::string> audio;
    };
    std::unordered_map<std::string, TabFacts> tab_facts;

    {
        std::lock_guard lock{mutex_};

        const std::size_t item_count =
            (document_.contains("items") && document_["items"].is_array())
                ? document_["items"].size() : 0;
        project_block = json{
            {"name",           document_.value("name", "")},
            {"itemCount",      item_count},
            {"hasOpenProject", item_count > 0 || !project_file_path_.empty()},
            {"audioLoading",   loading_audio_.load(std::memory_order_acquire)},
        };

        // Walk the playlist tree recording every item's display facts and its
        // index path — the same path /api/transport/play_index accepts.
        std::function<void(const json&, std::vector<int>&)> walk;
        walk = [&](const json& arr, std::vector<int>& path) {
            if (!arr.is_array()) return;
            for (int i = 0; i < static_cast<int>(arr.size()); ++i) {
                const auto& it = arr[i];
                if (!it.is_object()) continue;
                path.push_back(i);
                const std::string uuid = it.value("uuid", std::string{});
                if (!uuid.empty()) {
                    ItemFacts f;
                    f.name      = it.value("displayName", std::string{});
                    f.color     = it.value("color", std::string{});
                    f.type      = it.value("type",  std::string{});
                    f.duration  = it.value("duration", 0.0);
                    f.in_point  = it.value("inPoint",  0.0);
                    f.out_point = it.value("outPoint", 0.0);
                    f.index     = path;
                    facts.emplace(uuid, std::move(f));
                }
                if (it.value("type", std::string{}) == "group" &&
                    it.contains("children")) {
                    walk(it["children"], path);
                }
                path.pop_back();
            }
        };
        std::vector<int> path;
        if (document_.contains("items")) walk(document_["items"], path);

        // Cart-only items live outside the playlist tree — record their names
        // so cart bindings resolve, but with no index path.
        if (document_.contains("cartOnlyItems") && document_["cartOnlyItems"].is_array()) {
            for (const auto& it : document_["cartOnlyItems"]) {
                if (!it.is_object()) continue;
                const std::string uuid = it.value("uuid", std::string{});
                if (uuid.empty() || facts.count(uuid)) continue;
                ItemFacts f;
                f.name      = it.value("displayName", std::string{});
                f.color     = it.value("color", std::string{});
                f.type      = it.value("type",  std::string{});
                f.duration  = it.value("duration", 0.0);
                f.in_point  = it.value("inPoint",  0.0);
                f.out_point = it.value("outPoint", 0.0);
                facts.emplace(uuid, std::move(f));
            }
        }

        cue_pairs.reserve(item_uuid_to_cue_.size());
        for (const auto& [uuid, cue] : item_uuid_to_cue_) {
            double duration = 0.0;
            if (auto it = cues_.find(cue.value); it != cues_.end())
                duration = it->second.duration_seconds;
            cue_pairs.emplace_back(uuid, cue, duration);
        }

        override_uuid = next_item_override_;
        selected_uuid = selected_item_uuid_;
        show_mode_now = show_mode_;
        locale_now    = default_ui_locale_;
        trigger_seq   = item_trigger_seq_;
        if (document_.contains("settings") && document_["settings"].is_object())
            go_from_latest = json_get_or(document_["settings"], "goContinuesFrom", std::string{}) == "latest";

        if (document_.contains("cartItems") && document_["cartItems"].is_array()) {
            for (const auto& c : document_["cartItems"]) {
                if (c.is_object()) cart_bindings.push_back(c);
            }
        }
        cart_pages = tabs::pages_or_default(document_);
        const json* show_tabs = tabs::tab_list(document_);
        const auto add_tab = [&](const std::string& id, const json* tab) {
            TabFacts t;
            if (tab) {
                t.name  = tab->value("name", std::string{});
                t.color = tab->value("color", std::string{});
            }
            t.audio = tabs::audio_uuids_in_tab(document_, id);
            tab_facts.emplace(id, std::move(t));
        };
        if (show_tabs) {
            for (const auto& t : *show_tabs) add_tab(t.value("id", std::string{}), &t);
        }
        // A cart can name a tab of a show that has only its one implicit tab.
        for (const auto& c : cart_bindings) {
            const std::string target = c.value("itemUuid", std::string{});
            const std::string id = tabs::tab_id_of_target(target);
            if (!id.empty() && !tab_facts.count(id) && !show_tabs) add_tab(id, nullptr);
        }
    }

    // Engine pass: which cues are on air, and where are their playheads.
    struct OnAir {
        std::string           uuid;
        std::string           cue_id;
        audio::TransportState transport;
        double                playhead = 0.0;
        double                duration = 0.0;
    };
    std::vector<OnAir> on_air;
    for (const auto& [uuid, cue, duration] : cue_pairs) {
        auto* pi = engine_.find_cue(cue);
        if (!pi) continue;
        const auto s = pi->stats();
        if (s.transport == audio::TransportState::Stopped) continue;
        on_air.push_back(OnAir{uuid, cue.value, s.transport, s.playhead_seconds, duration});
    }
    // Document order (index path, lexicographic); cart-only items last.
    std::sort(on_air.begin(), on_air.end(), [&](const OnAir& a, const OnAir& b) {
        const auto& ia = facts[a.uuid].index;
        const auto& ib = facts[b.uuid].index;
        if (ia.empty() != ib.empty()) return ib.empty();
        return ia < ib;
    });

    json playing = json::array();
    for (const auto& e : on_air) {
        const auto& f = facts[e.uuid];
        // Effective bounds honour inPoint / outPoint trims the same way the
        // client's transport display does.
        const double duration  = (f.duration > 0.0) ? f.duration : e.duration;
        const double end       = (f.out_point > f.in_point) ? f.out_point
                                : (duration > 0.0 ? duration : e.playhead);
        const double elapsed   = std::max(0.0, e.playhead - f.in_point);
        const double eff_dur   = std::max(0.0, end - f.in_point);
        json entry{
            {"itemUuid",     e.uuid},
            {"cueId",        e.cue_id},
            {"name",         f.name},
            {"color",        f.color},
            {"transport",    transport_state_name(e.transport)},
            {"paused",       e.transport == audio::TransportState::Paused},
            {"playheadSec",  e.playhead},
            {"elapsedSec",   elapsed},
            {"durationSec",  eff_dur},
            {"remainingSec", std::max(0.0, eff_dur - elapsed)},
        };
        if (!f.index.empty()) entry["index"] = f.index;
        // Firing order, so a control surface can show the cue the operator
        // triggered last rather than the topmost one in the playlist.
        if (auto ts = trigger_seq.find(e.uuid); ts != trigger_seq.end())
            entry["triggerSeq"] = ts->second;
        playing.push_back(std::move(entry));
    }

    // Effective "Up Next": user override first, else derived from the
    // currently-playing item's endBehavior (client GO-button parity).
    std::string next_uuid   = override_uuid;
    std::string next_source = next_uuid.empty() ? "" : "override";
    if (next_uuid.empty() && !on_air.empty()) {
        // The same cue decides as for GO (on_air_for_go): the one fired first,
        // or with goContinuesFrom "latest" the one fired last (R2-08).
        std::vector<const OnAir*> by_recency;
        for (const auto& e : on_air) by_recency.push_back(&e);
        const auto seq_of = [&](const std::string& u) {
            const auto it = trigger_seq.find(u);
            return it != trigger_seq.end() ? it->second : 0LL;
        };
        std::stable_sort(by_recency.begin(), by_recency.end(), [&](const OnAir* a, const OnAir* b) {
            return go_from_latest ? seq_of(a->uuid) > seq_of(b->uuid)
                                  : seq_of(a->uuid) < seq_of(b->uuid);
        });
        std::lock_guard lock{mutex_};
        for (const auto* e : by_recency) {
            const auto n = resolve_next_item_locked(e->uuid);
            if (!n.empty()) { next_uuid = n; next_source = "auto"; break; }
        }
    }
    json next = nullptr;
    if (!next_uuid.empty()) {
        next = json{{"itemUuid", next_uuid}, {"source", next_source}};
        if (auto it = facts.find(next_uuid); it != facts.end()) {
            next["name"]  = it->second.name;
            next["color"] = it->second.color;
            next["type"]  = it->second.type;
            if (!it->second.index.empty()) next["index"] = it->second.index;
        }
    }

    // Selected playlist item. Reported even when the uuid has gone stale (the
    // item was deleted by another client) so a surface can tell "selection
    // points nowhere" apart from "nothing is selected".
    json selection = nullptr;
    if (!selected_uuid.empty()) {
        selection = json{{"itemUuid", selected_uuid}};
        if (auto it = facts.find(selected_uuid); it != facts.end()) {
            selection["name"]  = it->second.name;
            selection["color"] = it->second.color;
            selection["type"]  = it->second.type;
            if (!it->second.index.empty()) selection["index"] = it->second.index;
        }
        selection["onAir"] = std::any_of(on_air.begin(), on_air.end(),
                                         [&](const OnAir& e){ return e.uuid == selected_uuid; });
    }

    // Cart bindings, decorated with the bound item's name, colour + live state.
    // `slot` is the raw slot number POST /api/transport/cart/<slot>/play takes;
    // `page` (position in the tab strip) and `cart` (position on that page) are
    // what /api/transport/cart/<page>/<cart>/play takes, and `address` is the
    // two joined. A slot no page shows (its page was removed, or shrunk below
    // it) is left out: nothing can fire it. A cart bound to a whole playlist
    // tab carries the tab's name and colour and plays while any of its cues do.
    json cart = json::array();
    const auto on_air_has = [&](const std::string& uuid) {
        return std::any_of(on_air.begin(), on_air.end(),
                           [&](const OnAir& e){ return e.uuid == uuid; });
    };
    for (const auto& c : cart_bindings) {
        const int slot = c.value("slot", -1);
        const std::string uuid = c.value("itemUuid", std::string{});
        if (slot < 0 || uuid.empty()) continue;
        int page_index = -1, position = -1;
        const json* page = nullptr;
        for (std::size_t p = 0; p < cart_pages.size(); ++p) {
            const int base = cart_pages[p].value("slotBase", 0);
            const int size = cart_pages[p].value("size", tabs::kDefaultCartsPerPage);
            if (slot >= base && slot < base + size) {
                page_index = static_cast<int>(p);
                position   = slot - base;
                page       = &cart_pages[p];
                break;
            }
        }
        if (!page) continue;
        json entry{{"slot", slot}, {"itemUuid", uuid},
                   {"page", page_index}, {"cart", position},
                   {"address", std::to_string(page_index) + "," + std::to_string(position)},
                   {"pageId", page->value("id", std::string{})},
                   {"pageName", page->value("name", std::string{})}};
        if (const std::string tab_id = tabs::tab_id_of_target(uuid); !tab_id.empty()) {
            entry["type"]  = "tab";
            entry["tabId"] = tab_id;
            bool tab_playing = false;
            if (auto t = tab_facts.find(tab_id); t != tab_facts.end()) {
                entry["name"]  = t->second.name;
                entry["color"] = t->second.color;
                tab_playing = std::any_of(t->second.audio.begin(), t->second.audio.end(), on_air_has);
            }
            entry["playing"] = tab_playing;
        } else {
            if (auto it = facts.find(uuid); it != facts.end()) {
                entry["name"]  = it->second.name;
                entry["color"] = it->second.color;
                entry["type"]  = it->second.type;
            }
            entry["playing"] = on_air_has(uuid);
        }
        cart.push_back(std::move(entry));
    }
    std::sort(cart.begin(), cart.end(), [](const json& a, const json& b) {
        return std::make_pair(a.value("page", 0), a.value("cart", 0)) <
               std::make_pair(b.value("page", 0), b.value("cart", 0));
    });

    // Buses: names, levels and flags only, for Companion-style control
    // surfaces (D23: meters ride the separate `meters` WS broadcast, not
    // this snapshot). Deliberately compact — no `dsp` block, no
    // `itemUuids`; a controller wants "what is it called and what state is
    // it in", not the mixer's internals.
    json buses_arr = json::array();
    for (const auto& b : list_buses()) {
        const char* kind = output_kind_name(b.def.output_kind);
        json entry{
            {"id",      b.def.id},
            {"name",    b.def.display_name},
            {"color",   b.def.color},
            {"order",   b.def.order},
            {"width",   b.def.width},
            {"gainDb",  b.def.gain_db},
            {"mute",    b.def.muted},
            {"pfl",     b.pfl},
            {"bound",   b.bound},
            {"master",  b.def.master},
            {"preview", b.def.preview},
            {"masters", b.masters ? json{b.masters->first, b.masters->second} : json{}},
            {"output",  json{{"type", kind}, {"target", b.def.output_target}}},
            // Sends ride the compact snapshot too: a control surface that can
            // set a send level needs to know the sends exist, and there is no
            // other broadcast that would carry them.
            {"sends",   bus_sends_to_json(b.def)},
        };
        if (b.def.preview) entry["monoCheck"] = b.mono_check;
        buses_arr.push_back(std::move(entry));
    }

    return json{
        {"buses",   std::move(buses_arr)},
        {"project", std::move(project_block)},
        {"playing", std::move(playing)},
        {"next",    std::move(next)},
        {"selection", std::move(selection)},
        {"ui", json{
            {"showMode", show_mode_now},
            {"locale",   locale_now},
        }},
        {"master", json{
            {"gainDb",         engine_.master_gain_db()},
            {"limiterEnabled", engine_.limiter_enabled()},
        }},
        {"cart",    std::move(cart)},
        {"preview", json{
            {"active",   !current_preview_item_uuid().empty()},
            {"itemUuid", current_preview_item_uuid()},
        }},
    };
}

std::string ProjectState::go() {
    std::string target;
    {
        std::lock_guard lock{mutex_};
        target = next_item_override_;
    }
    const bool from_override = !target.empty();

    if (target.empty()) {
        // No override armed — derive from the currently-playing item's
        // endBehavior, the same fallback the client's GO button uses. With
        // several on air the show's goContinuesFrom decides: the one fired
        // first (the default, as 2.5 and the desktop's Up Next behave) or the
        // one fired last — never whichever an unordered map listed first
        // (F-19, R2-08).
        const auto on_air = on_air_for_go();
        std::lock_guard lock{mutex_};
        for (const auto& u : on_air) {
            const auto n = resolve_next_item_locked(u);
            if (!n.empty()) { target = n; break; }
        }
    }

    if (target.empty()) return {};
    if (!trigger_item(target)) return {};
    // Consume the override only after a successful trigger so a GO against a
    // not-yet-loaded item doesn't silently disarm the operator's choice.
    if (from_override) set_next_item_override("");
    return target;
}

std::vector<std::string> ProjectState::on_air_by_recency() const {
    std::vector<std::pair<std::string, audio::CueId>> pairs;
    std::unordered_map<std::string, long long> seq;
    {
        std::lock_guard lock{mutex_};
        pairs.reserve(item_uuid_to_cue_.size());
        for (const auto& [u, c] : item_uuid_to_cue_) pairs.emplace_back(u, c);
        seq = item_trigger_seq_;
    }
    std::vector<std::string> on_air;
    for (const auto& [u, c] : pairs) {
        if (auto* pi = engine_.find_cue(c)) {
            if (pi->stats().transport != audio::TransportState::Stopped) on_air.push_back(u);
        }
    }
    const auto seq_of = [&](const std::string& u) {
        const auto it = seq.find(u);
        return it != seq.end() ? it->second : 0LL;
    };
    std::stable_sort(on_air.begin(), on_air.end(), [&](const std::string& a, const std::string& b) {
        return seq_of(a) > seq_of(b);
    });
    return on_air;
}

std::vector<std::string> ProjectState::on_air_for_go() const {
    bool latest = false;
    {
        std::lock_guard lock{mutex_};
        if (document_.contains("settings") && document_["settings"].is_object())
            latest = json_get_or(document_["settings"], "goContinuesFrom", std::string{}) == "latest";
    }
    auto on_air = on_air_by_recency();
    if (!latest) std::reverse(on_air.begin(), on_air.end());
    return on_air;
}

std::string ProjectState::stop_current_cue(std::optional<long long> fade_ms) {
    // The cue fired most recently that is still going. One already leaving
    // over its stop fade has been stopped: a second press moves on to the one
    // before it rather than cutting it (R2-13). A paused cue counts only when
    // nothing is sounding.
    std::vector<std::pair<std::string, audio::TransportState>> on_air;
    for (const auto& u : on_air_by_recency()) {
        audio::CueId cue;
        {
            std::lock_guard lock{mutex_};
            const auto it = item_uuid_to_cue_.find(u);
            if (it == item_uuid_to_cue_.end()) continue;
            cue = it->second;
        }
        if (auto* pi = engine_.find_cue(cue)) on_air.emplace_back(u, pi->stats().transport);
    }
    std::string target;
    for (const auto& [u, t] : on_air)
        if (t == audio::TransportState::Playing || t == audio::TransportState::FadingIn) { target = u; break; }
    if (target.empty())
        for (const auto& [u, t] : on_air)
            if (t == audio::TransportState::Paused) { target = u; break; }
    if (target.empty()) return {};
    stop_item(target, fade_ms);
    return target;
}

std::string ProjectState::cart_slot_item_uuid(int slot) const {
    std::lock_guard lock{mutex_};
    if (!document_.contains("cartItems") || !document_["cartItems"].is_array())
        return {};
    for (const auto& c : document_["cartItems"]) {
        if (c.is_object() && c.value("slot", -1) == slot)
            return c.value("itemUuid", std::string{});
    }
    return {};
}

// Dispatch by item type: audio → play_item; group → walk startBehavior
// (play-first plays the first child recursively; play-all triggers every
// child). Mirrors the client's triggerGroup() so auto-next / Up Next
// override / goto-item behave consistently when the target is a group.
bool ProjectState::trigger_item(const std::string& uuid,
                                double fade_in_override_sec,
                                const audio::CueId& exclude_from_ducking) {
  // Guard the whole body: a malformed item field must never throw uncaught
  // into the network layer. 
  try {
    // A cart bound to a whole playlist tab starts it from its first cue (#61).
    if (tabs::is_tab_target(uuid)) {
        std::string first;
        {
            std::lock_guard lock{mutex_};
            first = tabs::first_playable_in_tab(document_, tabs::tab_id_of_target(uuid));
        }
        RunTabScope run{tabs::tab_id_of_target(uuid)};
        return !first.empty() && trigger_item(first, fade_in_override_sec, exclude_from_ducking);
    }

    // Look up the item's type and (for groups) startBehavior + children.
    std::string type;
    std::string start_action;
    std::vector<std::string> child_uuids;
    {
        std::lock_guard lock{mutex_};
        json* found = nullptr;
        json& doc = document_;
        std::function<void(json&)> walk;
        walk = [&](json& arr) {
            if (found || !arr.is_array()) return;
            for (auto& it : arr) {
                if (found) return;
                if (!it.is_object()) continue;
                if (it.value("uuid", std::string{}) == uuid) { found = &it; return; }
                if (it.value("type", std::string{}) == "group" &&
                    it.contains("children")) walk(it["children"]);
            }
        };
        if (doc.contains("items"))              walk(doc["items"]);
        if (!found && doc.contains("cartOnlyItems")) walk(doc["cartOnlyItems"]);
        if (!found) return false;

        type = found->value("type", std::string{});
        if (type == "group") {
            if (found->contains("startBehavior") &&
                (*found)["startBehavior"].is_object()) {
                start_action = (*found)["startBehavior"]
                                   .value("action", std::string{"play-first"});
            } else {
                start_action = "play-first";
            }
            if (found->contains("children") && (*found)["children"].is_array()) {
                for (auto& c : (*found)["children"]) {
                    if (c.is_object()) {
                        auto u = c.value("uuid", std::string{});
                        if (!u.empty()) child_uuids.push_back(std::move(u));
                    }
                }
            }
        }
    }

    if (type == "audio") {
        return play_item(uuid, fade_in_override_sec, exclude_from_ducking);
    }
    if (type == "group") {
        if (child_uuids.empty()) return false;
        // A group that was itself armed as "Up Next" is being started now, so
        // the arming is spent. play_item() below only ever sees the CHILD uuid,
        // so it can't recognise the group and would leave the arming standing —
        // which then blocked the group's 2nd child from being armed when its
        // 1st finished.
        {
            bool armed_here = false;
            {
                std::lock_guard lock{mutex_};
                armed_here = (next_item_override_ == uuid);
            }
            if (armed_here) set_next_item_override("", /*manual=*/false);
        }
        if (start_action == "play-all") {
            bool any = false;
            for (const auto& cu : child_uuids) {
                if (trigger_item(cu, fade_in_override_sec, exclude_from_ducking)) any = true;
            }
            return any;
        }
        // Default / "play-first": trigger only the first child.
        return trigger_item(child_uuids.front(), fade_in_override_sec, exclude_from_ducking);
    }
    return false;
  } catch (const std::exception& e) {
    Logger::error("ProjectState::trigger_item('{}') failed: {}", uuid, e.what());
    return false;
  }
}

// ---------------------------------------------------------------------------
// Per-device routing — each cue with a `deviceOverride` is wired through a
// dedicated mixer + pair of master channels into that specific output
// device. Items without an override fall through to the engine's default
// Main mixer (master channels 0/1, default device).
// ---------------------------------------------------------------------------
audio::MixerChannelId
ProjectState::ensure_device_routing(const std::string& device_name) {
    if (device_name.empty()) return {};
    {
        std::lock_guard lock{mutex_};
        auto it = device_routings_.find(device_name);
        if (it != device_routings_.end()) return it->second.mixer;
    }

    // Open device + allocate masters + create mixer (all engine APIs are
    // independently locked, so we don't hold our own mutex during them).
    const auto dev = engine_.open_device_by_name(device_name);
    if (dev.empty()) {
        Logger::warn("ensure_device_routing: could not open '{}'", device_name);
        return {};
    }

    // Create the strip before reserving the master pair. A refused strip then
    // costs nothing to unwind, whereas reserving first would strand the pair —
    // next_override_master_ only ever moves upward within a project.
    const auto mixer = engine_.create_mixer_channel(
        "Output: " + device_name);
    if (mixer.empty()) {
        Logger::error("ensure_device_routing: no mixer strip available for '{}'; "
                      "item will use default routing", device_name);
        return {};
    }

    audio::MasterChannelIndex master_l = 0;
    audio::MasterChannelIndex master_r = 0;
    bool exhausted = false;
    {
        std::lock_guard lock{mutex_};
        // Bound-check master allocation. Each distinct device override consumes
        // a pair of master channels growing upward from next_override_master_,
        // while the top two channels of the bus are reserved for preview.
        // Never allocate into or past that reserve — doing so would collide with
        // preview output or run past the engine's master bus width.
        if (!allocate_master_pair_locked(master_l, master_r)) {
            Logger::error(
                "ensure_device_routing: out of master channels for '{}' "
                "(next={}, bus_width={}); item will use default routing "
                "instead of a dedicated device master",
                device_name, next_override_master_,
                engine_.config().master_channels);
            exhausted = true;
        }
    }
    if (exhausted) {
        engine_.remove_mixer_channel(mixer);   // engine takes its own lock
        return {};
    }

    engine_.assign_master_to_device(master_l, dev, 0);
    engine_.assign_master_to_device(master_r, dev, 1);
    engine_.route_mixer_to_master(mixer, master_l, 0.0f, 0);   // strip L lane
    engine_.route_mixer_to_master(mixer, master_r, 0.0f, 1);   // strip R lane

    {
        std::lock_guard lock{mutex_};
        device_routings_[device_name] = DeviceRouting{
            dev, mixer, master_l, master_r,
        };
    }
    Logger::info("ensure_device_routing: '{}' → mixer '{}' (masters {}/{})",
                 device_name, mixer.value, master_l, master_r);
    return mixer;
}

void ProjectState::reroute_items_to_buses(const std::vector<std::string>& item_uuids) {
    // Resolve everything under the lock, route with it released: route_cue_to_-
    // mixer calls into the engine, which takes its own.
    std::vector<std::pair<audio::CueId, audio::MixerChannelId>> moves;
    {
        std::lock_guard lock{mutex_};
        for (const auto& uuid : item_uuids) {
            const auto cit = item_uuid_to_cue_.find(uuid);
            if (cit == item_uuid_to_cue_.end()) continue;   // not loaded; play_item will route it
            const auto mixer = mixer_for_bus(resolve_item_bus(uuid));
            if (mixer.empty()) continue;
            moves.emplace_back(cit->second, mixer);
        }
    }

    // Moving a cue between buses is a re-patch, not a fade. It is seamless in
    // the ordinary case — the samples simply arrive at the master through a
    // different accumulator, at the same gain — and audibly abrupt only when
    // the two buses differ in level, mute or output, which is precisely the
    // change the operator just asked for.
    for (const auto& [cue, mixer] : moves) route_cue_to_mixer(cue, mixer);

    // route_cue_to_mixer drops every item->mixer route this cue had, the
    // synthetic LTC channel included, so timecode has to be re-established or
    // re-assigning the bus of an LTC-enabled cue would silently kill its
    // output. Same call play_item makes straight after routing.
    if (!moves.empty()) apply_ltc_output_routing();
}

void ProjectState::route_cue_to_mixer(const audio::CueId& cue,
                                      const audio::MixerChannelId& mixer) {
    auto* pi = engine_.find_cue(cue);
    if (!pi) return;
    const auto src_count = pi->source_channel_count();
    // The LTC synthetic channel is always the LAST source channel — it must
    // never feed the audible mixer (it gets its own output routing from
    // apply_ltc_output_routing()). Only the real audio channels route here.
    const audio::ChannelCount audio_count =
        (pi->desc().ltc_enabled && src_count > 0) ? src_count - 1 : src_count;

    // Drop ALL prior item-to-mixer routes for this cue — including the engine's
    // auto-created "Main" mixer, which ProjectState does NOT track by id. The
    // previous implementation only unrouted from mixers we knew about (mixers_
    // + device_routings_), so a cue pinned to a specific output device stayed
    // routed to Main → the platform-default device as well and played out of
    // both. (The LTC synthetic channel is re-established by the
    // apply_ltc_output_routing() call that follows routing in play_item.)
    engine_.unroute_item_from_all_mixers(cue);

    if (audio_count == 1) {
        // Mono cue: fan the single channel across both strip lanes (centre).
        engine_.route_item_source_to_mixer(cue, 0, mixer, 0.0f,
                                           audio::kAllMixerLanes);
    } else {
        // Stereo (or wider): L → lane 0, R → lane 1, preserving the image.
        for (audio::ChannelIndex c = 0;
             c < std::min<audio::ChannelCount>(audio::kMixerLanes, audio_count); ++c) {
            engine_.route_item_source_to_mixer(cue, c, mixer, 0.0f, c);
        }
    }
}

// ---------------------------------------------------------------------------
// Preview routing — independent playback of a cue through the configured
// preview device, used for DJ-style pre-listening. The infrastructure
// (device + mixer + master assignments) is set up lazily on first preview
// and reused for subsequent ones.
// ---------------------------------------------------------------------------
// Unwire every per-device override routing and release its master pair.
//
// These live only in device_routings_ — the engine knows about the mixer strip
// and the master assignments, but nothing else tracks them. Dropping the map
// alone would strand the strips and permanently consume master channels:
// next_override_master_ only ever moves upward, so switching projects enough
// times in one session exhausts the bus and every subsequent device override
// silently falls back to default routing.
//
// Devices themselves are left open on purpose. Reopening one is the expensive
// part (which is why preview caches its device), and the engine reuses open
// devices by name, so nothing is gained by closing them here.
void ProjectState::release_device_routings_locked() {
    for (auto& [name, dr] : device_routings_) {
        // remove_mixer_channel() also drops the strip's mixer->master sends and
        // any item->mixer sends pointing at it, so only the master->device
        // assignments need clearing explicitly.
        engine_.remove_mixer_channel(dr.mixer);
        engine_.clear_master_assignment(dr.master_l);
        engine_.clear_master_assignment(dr.master_r);
    }
    if (!device_routings_.empty()) {
        Logger::debug("released {} device-override routing(s)", device_routings_.size());
    }
    device_routings_.clear();
    next_override_master_ = kFirstOverrideMaster;
}

// ---------------------------------------------------------------------------
// Buses
//
// A bus is the user-facing name for an engine mixer strip. Items and groups
// carry a busId and nothing else about routing; the bus decides where the
// audio goes. Definitions live in document_["buses"] and are materialised onto
// engine strips whenever a project loads.
// ---------------------------------------------------------------------------
namespace {
} // namespace

// Declared in the header: the control server serialises buses too.
void merge_bus_dsp(const json& src, BusDsp& out) {
    if (!src.is_object()) return;
    out.eq_enabled  = src.value("eqEnabled",  out.eq_enabled);
    out.dyn_enabled = src.value("dynEnabled", out.dyn_enabled);
    const auto filter = [](const json& f, BusFilter& o) {
        if (!f.is_object()) return;
        o.freq_hz = f.value("freq", o.freq_hz);
        o.q       = std::clamp(f.value("q", o.q), 0.1f, 40.0f);
    };
    if (src.contains("hpf")) filter(src["hpf"], out.hpf);
    if (src.contains("lpf")) filter(src["lpf"], out.lpf);
    if (src.contains("gate") && src["gate"].is_object()) {
        const auto& g = src["gate"];
        auto& o = out.gate;
        out.gate_on   = g.value("on", out.gate_on);
        o.threshold_db = std::clamp(g.value("threshold", o.threshold_db), -80.0f, 0.0f);
        o.ratio        = std::clamp(g.value("ratio",     o.ratio),         1.0f, 20.0f);
        o.range_db     = std::clamp(g.value("range",     o.range_db),    -80.0f, 0.0f);
        o.attack_ms    = std::clamp(g.value("attack",    o.attack_ms),     0.1f, 100.0f);
        o.hold_ms      = std::clamp(g.value("hold",      o.hold_ms),       0.0f, 1000.0f);
        o.release_ms   = std::clamp(g.value("release",   o.release_ms),    5.0f, 5000.0f);
    }
    if (src.contains("comp") && src["comp"].is_object()) {
        const auto& k = src["comp"];
        auto& o = out.comp;
        out.comp_on   = k.value("on", out.comp_on);
        // Ranges match the surface's knobs. The ratio runs to 60:1 rather than
        // the gate's 20 because the top of this control is meant to be a
        // limiter setting, not a heavier compressor.
        o.threshold_db = std::clamp(k.value("threshold", o.threshold_db), -60.0f, 0.0f);
        o.ratio        = std::clamp(k.value("ratio",     o.ratio),          1.0f, 60.0f);
        o.makeup_db    = std::clamp(k.value("makeup",    o.makeup_db),    -12.0f, 24.0f);
        o.attack_ms    = std::clamp(k.value("attack",    o.attack_ms),      0.1f, 300.0f);
        o.knee_db      = std::clamp(k.value("knee",      o.knee_db),        0.0f, 24.0f);
        o.release_ms   = std::clamp(k.value("release",   o.release_ms),     5.0f, 5000.0f);
    }
    if (src.contains("width") && src["width"].is_object()) {
        const auto& w = src["width"];
        auto& o = out.width;
        // 2.0 is the conventional top of a width control: past it the phantom
        // centre is so far down that lead material sounds hollow, and the mono
        // sum starts losing it altogether.
        o.width        = std::clamp(w.value("width",      o.width),        0.0f, 2.0f);
        o.bass_mono_hz = std::clamp(w.value("bassMonoHz", o.bass_mono_hz), 20.0f, 500.0f);
        o.bass_mono_q  = std::clamp(w.value("bassMonoQ",  o.bass_mono_q),   0.1f, 4.0f);
    }
    if (src.contains("eq") && src["eq"].is_array()) {
        // Index-wise, as it always was: an element merges onto the band in the
        // same slot, a shorter array leaves the rest alone, and an element past
        // the end adds a band. Removing one is `on: false` on its slot.
        const auto& arr = src["eq"];
        const std::size_t n = std::min(arr.size(), kBusEqBands);
        if (out.eq.size() < n) out.eq.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            if (!arr[i].is_object()) continue;
            auto& b = out.eq[i];
            const auto& e = arr[i];
            b.freq_hz = std::clamp(e.value("freq", b.freq_hz), 10.0f, 24000.0f);
            b.gain_db = std::clamp(e.value("gain", b.gain_db), -24.0f, 24.0f);
            b.q       = std::clamp(e.value("q", b.q), 0.1f, 40.0f);
            // Past 2 a shelf overshoots into a resonant peak at the corner,
            // which is not what the control means; the engine clamps too.
            b.slope   = std::clamp(e.value("slope", b.slope), 0.1f, 2.0f);
            b.on      = e.value("on", b.on);
            BusEqType t = b.type;
            if (e.contains("type") && e["type"].is_string()) t = eq_type_from_string(e["type"].get<std::string>(), t);
            // The pre-2.5 `shelf` flag, when it disagrees with the type: a
            // client that only knows the flag (or re-sent a band with only the
            // flag changed). It keeps its positional meaning — band 0 turns up
            // the bottom, band 3 the top — and is refused on any other band,
            // as it always was.
            if (e.contains("shelf") && e["shelf"].is_boolean()) {
                const bool want = e["shelf"].get<bool>();
                const bool is_shelf = t == BusEqType::LowShelf || t == BusEqType::HighShelf;
                if (want && !is_shelf) {
                    if (i == 0)                       t = BusEqType::LowShelf;
                    else if (i == kLegacyEqBands - 1) t = BusEqType::HighShelf;
                } else if (!want && is_shelf) {
                    t = BusEqType::Bell;
                }
            }
            b.type = t;
        }
        // Switched-off bands at the end have nothing after them to shift, so
        // they can go.
        while (!out.eq.empty() && !out.eq.back().on) out.eq.pop_back();
    }
}

const char* eq_type_name(BusEqType t) {
    switch (t) {
        case BusEqType::LowShelf:  return "lowShelf";
        case BusEqType::HighShelf: return "highShelf";
        case BusEqType::LowCut:    return "lowCut";
        case BusEqType::HighCut:   return "highCut";
        case BusEqType::Notch:     return "notch";
        default:                   return "bell";
    }
}

BusEqType eq_type_from_string(const std::string& s, BusEqType fallback) {
    if (s == "bell")      return BusEqType::Bell;
    if (s == "lowShelf")  return BusEqType::LowShelf;
    if (s == "highShelf") return BusEqType::HighShelf;
    if (s == "lowCut")    return BusEqType::LowCut;
    if (s == "highCut")   return BusEqType::HighCut;
    if (s == "notch")     return BusEqType::Notch;
    return fallback;
}

json bus_dsp_to_json(const BusDsp& d) {
    json eq = json::array();
    for (const auto& b : d.eq) {
        // `shelf` is written alongside `type` for clients that predate it.
        const bool shelf = b.type == BusEqType::LowShelf || b.type == BusEqType::HighShelf;
        eq.push_back(json{{"freq",  b.freq_hz}, {"gain",  b.gain_db}, {"q", b.q},
                          {"shelf", shelf},     {"slope", b.slope},
                          {"type",  eq_type_name(b.type)}, {"on", b.on}});
    }
    return json{
        {"eqEnabled",  d.eq_enabled},
        {"dynEnabled", d.dyn_enabled},
        {"hpf", json{{"freq", d.hpf.freq_hz}, {"q", d.hpf.q}}},
        {"lpf", json{{"freq", d.lpf.freq_hz}, {"q", d.lpf.q}}},
        {"eq",  std::move(eq)},
        {"gate", json{
            {"on",        d.gate_on},
            {"threshold", d.gate.threshold_db},
            {"ratio",     d.gate.ratio},
            {"range",     d.gate.range_db},
            {"attack",    d.gate.attack_ms},
            {"hold",      d.gate.hold_ms},
            {"release",   d.gate.release_ms},
        }},
        {"comp", json{
            {"on",        d.comp_on},
            {"threshold", d.comp.threshold_db},
            {"ratio",     d.comp.ratio},
            {"makeup",    d.comp.makeup_db},
            {"attack",    d.comp.attack_ms},
            {"knee",      d.comp.knee_db},
            {"release",   d.comp.release_ms},
        }},
        {"width", json{
            {"width",      d.width.width},
            {"bassMonoHz", d.width.bass_mono_hz},
            {"bassMonoQ",  d.width.bass_mono_q},
        }},
    };
}

namespace {

// Human-readable, stable-ish bus id derived from a name, so the document stays
// legible instead of carrying opaque uuids. Uniqueness is the caller's problem.
std::string bus_id_from_name(const std::string& name) {
    std::string id;
    for (char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c))) id += static_cast<char>(std::tolower(c));
        else if (!id.empty() && id.back() != '-')        id += '-';
    }
    while (!id.empty() && id.back() == '-') id.pop_back();
    return id.empty() ? std::string{"bus"} : id;
}
}  // namespace

// Parse an output spec as the API and the document carry it. "master" is the
// retired kind (D25): accepted for one release and mapped to a bus→bus send
// into the master-role bus, whose id the caller supplies because at load time
// the roles are settled after every bus has been read.
namespace {
struct ParsedOutput {
    BusOutputKind kind = BusOutputKind::Bus;
    std::string   target;
    bool          legacy_master = false;   // the word "master" was used
};
ParsedOutput parse_output_spec(const json& out) {
    ParsedOutput p;
    const auto kind = out.value("type", std::string{"master"});
    p.target = out.value("target", std::string{});
    if (kind == "bus")         { p.kind = BusOutputKind::Bus;    return p; }
    if (kind == "output")      { p.kind = BusOutputKind::Output; return p; }
    // "none": the bus goes nowhere by itself and leaves only by its sends.
    // Any target sent with it is discarded rather than kept — a stored
    // destination that nothing reads would come back the next time the kind
    // changed and route the bus somewhere the operator had stopped choosing.
    if (kind == "none")        { p.kind = BusOutputKind::None; p.target.clear(); return p; }
    // "master", or anything unrecognised: the old default.
    p.kind          = BusOutputKind::Bus;
    p.target.clear();
    p.legacy_master = true;
    return p;
}
}  // namespace

const BusDef* ProjectState::master_bus_locked() const {
    for (const auto& b : buses_) if (b.master) return &b;
    return nullptr;
}

const BusDef* ProjectState::preview_bus_locked() const {
    for (const auto& b : buses_) if (b.preview) return &b;
    return nullptr;
}

std::string ProjectState::master_bus_id_locked() const {
    const BusDef* b = master_bus_locked();
    return b ? b->id : std::string{};
}

std::string ProjectState::preview_bus_id_locked() const {
    const BusDef* b = preview_bus_locked();
    return b ? b->id : std::string{};
}

void ProjectState::load_buses_locked() {
    // What this load has to invent on the operator's behalf (D12). Reset on
    // every load so an already-migrated document reports nothing.
    BusMigrationSummary summary;
    // A document with no `buses` key predates buses entirely: nothing in it
    // says where anything goes, so everything in it lands on the master bus
    // (D1). One with a key but a schema below 2 comes from round 1: it has
    // buses but no roles, and may carry the retired "master" output kind.
    const bool had_buses_key = document_.contains("buses") &&
                               document_["buses"].is_array();
    int schema = 0;
    if (document_.contains("busSchema") && document_["busSchema"].is_number())
        schema = document_["busSchema"].get<int>();

    buses_.clear();
    // The bus list is about to change, so anything previously reported as
    // unknown is worth reporting again if it is still unknown afterwards.
    warned_unknown_buses_.clear();
    std::unordered_set<std::string> seen;
    // Buses whose output was written as the retired "master" kind, or left
    // out entirely (which meant the same thing). Settled once the master
    // role is known.
    std::unordered_set<std::string> legacy_master_kind;

    if (had_buses_key) {
        for (const auto& b : document_["buses"]) {
            if (!b.is_object()) continue;
            BusDef d;
            d.id = b.value("id", std::string{});
            if (d.id.empty() || seen.count(d.id)) continue;   // drop junk / dupes
            d.display_name = b.value("name", d.id);
            d.color        = b.value("color", std::string{});
            d.order        = b.value("order", 0);
            d.width        = std::clamp(b.value("width", 2), 1, 2);
            d.gain_db      = b.value("gainDb", 0.0f);
            d.muted        = b.value("mute", false);
            d.pan          = std::clamp(b.value("pan", 0.0f), -1.0f, 1.0f);
            d.master       = b.value("master", false);
            d.preview      = b.value("preview", false);
            if (b.contains("dsp")) merge_bus_dsp(b["dsp"], d.dsp);
            ParsedOutput out;
            if (b.contains("output") && b["output"].is_object()) {
                out = parse_output_spec(b["output"]);
            } else {
                out.legacy_master = true;
            }
            d.output_kind   = out.kind;
            d.output_target = out.target;
            // Aux sends (M1). Absent in every pre-M1 document, which reads as
            // none — additive, so no busSchema bump and nothing to migrate.
            // Destinations are NOT validated here: the bus list is still being
            // built, so half of them do not exist yet. sanitise_bus_sends_locked
            // runs once the list is whole.
            if (b.contains("sends") && b["sends"].is_array()) {
                for (const auto& s : b["sends"]) {
                    if (!s.is_object()) continue;
                    BusDef::Send snd;
                    snd.id = s.value("id", std::string{});
                    if (snd.id.empty()) continue;
                    snd.level_db  = std::clamp(s.value("levelDb", 0.0f), -120.0f, 12.0f);
                    // An unknown tap reads as post rather than being dropped:
                    // a send at the wrong tap is audible and fixable, a send
                    // that vanished is neither.
                    snd.pre_fader = s.value("tap", std::string{"post"}) == "pre";
                    d.sends.push_back(std::move(snd));
                }
            }
            if (out.legacy_master) legacy_master_kind.insert(d.id);
            seen.insert(d.id);
            buses_.push_back(std::move(d));
        }
    }

    const auto find = [&](const std::string& id) -> BusDef* {
        for (auto& b : buses_) if (b.id == id) return &b;
        return nullptr;
    };
    const auto by_order = [](const BusDef& a, const BusDef& b) { return a.order < b.order; };

    // ---- Roles (D24 / D34 / D35) ----------------------------------------
    // A round-1 document has no role flags; its "main" and "monitor" buses
    // ARE the holders, and get the new stock names only if they still carry
    // the old ones — a renamed bus stays renamed.
    if (had_buses_key && schema < kBusSchemaVersion) {
        if (BusDef* m = find("main")) {
            if (!m->master) { m->master = true; summary.roles_migrated = true; }
            if (m->display_name == "Main") m->display_name = "Master";
        }
        if (BusDef* p = find("monitor")) {
            if (!p->preview) { p->preview = true; summary.roles_migrated = true; }
            if (p->display_name == "Monitor") p->display_name = "Preview";
        }
    }
    // Exactly one of each, never the same bus. Duplicates can only come from
    // a hand-edited document; the first by order keeps the role. A bus
    // claiming both keeps master — the house matters more than the phones —
    // and a preview holder is found or made below.
    std::stable_sort(buses_.begin(), buses_.end(), by_order);
    {
        bool have_master = false;
        for (auto& b : buses_) {
            if (!b.master) continue;
            if (have_master) {
                Logger::warn("bus '{}' also claims the master role; '{}' keeps it",
                             b.display_name, master_bus_locked()->display_name);
                b.master = false;
                summary.roles_migrated = true;
            }
            have_master = true;
            if (b.preview) {
                Logger::warn("bus '{}' claims both roles; it keeps master", b.display_name);
                b.preview = false;
                summary.roles_migrated = true;
            }
        }
        bool have_preview = false;
        for (auto& b : buses_) {
            if (!b.preview) continue;
            if (have_preview) {
                Logger::warn("bus '{}' also claims the preview role; '{}' keeps it",
                             b.display_name, preview_bus_locked()->display_name);
                b.preview = false;
                summary.roles_migrated = true;
            }
            have_preview = true;
        }
    }
    // No master holder: the first Output-kind bus by order is promoted, else
    // one is synthesised. A document with no buses at all is not being
    // migrated — it is getting the defaults — so only a document that brought
    // buses and lacked a holder counts.
    bool master_synthesised = false;
    if (!master_bus_locked()) {
        BusDef* promoted = nullptr;
        for (auto& b : buses_) {
            if (b.preview || b.output_kind != BusOutputKind::Output) continue;
            promoted = &b;
            break;
        }
        if (promoted) {
            promoted->master = true;
            summary.roles_migrated = true;
            Logger::warn("no bus carries the master role; promoting '{}' (it sends to '{}')",
                         promoted->display_name, promoted->output_target);
        } else {
            BusDef d;
            d.id            = kMasterBusId;
            for (int n = 2; find(d.id); ++n) d.id = std::string{kMasterBusId} + "-" + std::to_string(n);
            d.display_name  = "Master";
            d.order         = kMasterBusOrder;
            d.master        = true;
            d.output_kind   = BusOutputKind::Output;
            d.output_target = kMainOutputName;
            buses_.push_back(std::move(d));
            master_synthesised = true;
            if (had_buses_key) {
                summary.roles_migrated = true;
                Logger::warn("no bus carries the master role and none sends to an output; "
                             "synthesised '{}' -> '{}'", buses_.back().display_name, kMainOutputName);
            }
        }
    }
    if (!preview_bus_locked()) {
        BusDef d;
        d.id            = kPreviewBusId;
        for (int n = 2; find(d.id); ++n) d.id = std::string{kPreviewBusId} + "-" + std::to_string(n);
        d.display_name  = "Preview";
        d.order         = kPreviewBusOrder;
        d.preview       = true;
        d.output_kind   = BusOutputKind::Output;
        d.output_target = kPreviewOutputName;
        buses_.push_back(std::move(d));
        if (had_buses_key) {
            summary.roles_migrated = true;
            Logger::warn("no bus carries the preview role; synthesised '{}' -> '{}'",
                         buses_.back().display_name, kPreviewOutputName);
        }
    }
    const std::string master_id  = master_bus_id_locked();
    const std::string preview_id = preview_bus_id_locked();

    // ---- settings.defaultOutputDevice → the master bus -------------------
    // A project that named a default output device gets it moved onto the
    // master bus, as a logical output. Because an unmapped name resolves back
    // to a device of the same name, the audio keeps coming out of the same
    // place — but the project no longer decides which hardware that is, which
    // is the point: output binding belongs to the machine, not the show.
    // Only when the master bus does not already say where it goes.
    if (document_.contains("settings") && document_["settings"].is_object()) {
        auto& settings = document_["settings"];
        if (settings.contains("defaultOutputDevice") &&
            settings["defaultOutputDevice"].is_string()) {
            const auto device = settings["defaultOutputDevice"].get<std::string>();
            settings.erase("defaultOutputDevice");
            if (!device.empty()) {
                // A master that was the old Master kind, or one synthesised
                // just now for a pre-bus document (which is exactly where a
                // defaultOutputDevice comes from): the device name becomes
                // its target, so audio keeps coming out of the same place.
                if (BusDef* m = find(master_id);
                    m && (legacy_master_kind.count(m->id) || master_synthesised)) {
                    m->output_kind   = BusOutputKind::Output;
                    m->output_target = device;
                    legacy_master_kind.erase(m->id);
                    summary.main_output_migrated = true;
                    Logger::warn("migrated settings.defaultOutputDevice '{}' onto the master bus",
                                 device);
                }
            }
        }
    }

    // ---- The retired "master" output kind (D25) ---------------------------
    // A user bus that went "to master" now feeds the master bus as a bus→bus
    // send; the master bus itself, which used to BE the master, sends to the
    // built-in Main Out. Both are lossless: the audio lands where it did.
    for (auto& b : buses_) {
        if (!legacy_master_kind.count(b.id)) continue;
        if (b.id == master_id) {
            b.output_kind   = BusOutputKind::Output;
            b.output_target = kMainOutputName;
        } else {
            b.output_kind   = BusOutputKind::Bus;
            b.output_target = master_id;
        }
        // Only a document from the bus era is being migrated; the defaults
        // for a pre-bus or empty document are just the defaults.
        if (had_buses_key && schema < kBusSchemaVersion) summary.roles_migrated = true;
    }
    // A bus→bus send with no target meant "to master" too (the API never
    // writes one; a hand-edited document might).
    for (auto& b : buses_) {
        if (b.id != master_id && b.output_kind == BusOutputKind::Bus && b.output_target.empty())
            b.output_target = master_id;
    }

    // ---- settings.previewDevice → the preview bus (D28) ------------------
    // The one device name the document still carried. It becomes the preview
    // bus's target unless that target is already mapped — a real mapping is
    // the portable answer — and the key goes either way, so nothing reads it
    // after load. A device that is not on this machine leaves the preview
    // bus valid and silent, as any unresolvable preview target does.
    if (document_.contains("settings") && document_["settings"].is_object()) {
        auto& settings = document_["settings"];
        if (settings.contains("previewDevice")) {
            std::string device;
            if (settings["previewDevice"].is_string())
                device = settings["previewDevice"].get<std::string>();
            settings.erase("previewDevice");
            if (!device.empty()) {
                if (BusDef* pv = find(preview_id); pv && !outputs_.has(pv->output_target)) {
                    pv->output_kind   = BusOutputKind::Output;
                    pv->output_target = device;
                    summary.preview_device_migrated = 1;
                    Logger::warn("migrated settings.previewDevice '{}' onto the preview bus", device);
                }
            }
        }
    }

    // ---- settings.ltcDevice → settings.ltcOutput (D38) --------------------
    // The last device name a portable document carried (D21's one deliberate
    // exception). It becomes a LOGICAL output name, which is the same string
    // it always was — so a machine that really has that interface keeps
    // working with no operator action, because an unmapped name that names a
    // present device still resolves to it. What changes is the machine that
    // does NOT have it: timecode now goes nowhere instead of being handed to
    // open_device_by_name(), which falls back to the DEFAULT device and put
    // an LTC squeal into the house at every venue without the interface.
    //
    // An ltcOutput already in the document wins — the document has been here
    // before, or an operator chose an output by name — and ltcDevice goes
    // either way, so nothing reads it after load.
    if (document_.contains("settings") && document_["settings"].is_object()) {
        auto& settings = document_["settings"];
        if (settings.contains("ltcDevice")) {
            std::string device;
            if (settings["ltcDevice"].is_string())
                device = settings["ltcDevice"].get<std::string>();
            settings.erase("ltcDevice");
            const bool have_output =
                settings.contains("ltcOutput") && settings["ltcOutput"].is_string() &&
                !settings["ltcOutput"].get<std::string>().empty();
            if (!device.empty() && !have_output) {
                settings["ltcOutput"]      = device;
                summary.ltc_device_migrated = 1;
                Logger::warn("migrated settings.ltcDevice '{}' to settings.ltcOutput — "
                             "map that name in the output map to make it portable", device);
            }
        }
    }

    // ---- Validation (D25) ---------------------------------------------------
    // The rules the API enforces, applied to what came off disk. Each fix is
    // the conservative one: the role holders go to the built-in outputs,
    // feeders of the preview bus go to the house rather than into the phones.
    if (BusDef* m = find(master_id); m && m->output_kind != BusOutputKind::Output) {
        Logger::warn("the master bus '{}' must send to an output; moving it to '{}'",
                     m->display_name, kMainOutputName);
        m->output_kind   = BusOutputKind::Output;
        m->output_target = kMainOutputName;
        summary.roles_migrated = true;
    }
    if (BusDef* pv = find(preview_id); pv && pv->output_kind != BusOutputKind::Output) {
        Logger::warn("the preview bus '{}' must send to an output; moving it to '{}'",
                     pv->display_name, kPreviewOutputName);
        pv->output_kind   = BusOutputKind::Output;
        pv->output_target = kPreviewOutputName;
        summary.roles_migrated = true;
    }
    for (auto& b : buses_) {
        if (b.output_kind != BusOutputKind::Bus || b.output_target != preview_id) continue;
        Logger::warn("bus '{}' fed the preview bus, which nothing may feed; re-routed to the master bus",
                     b.display_name);
        b.output_target = master_id;
        summary.roles_migrated = true;
    }

    migrate_device_overrides_locked(summary);

    // Items that end up on the master bus because the document never said
    // otherwise. Only counted for a document that predates buses: one that
    // carries a `buses` key and leaves an item unassigned is expressing a
    // choice, not being migrated. Counted after the deviceOverride pass so
    // items that just gained a real bus are not reported as having fallen
    // back.
    if (!had_buses_key) {
        for_each_item(document_, [&](json& item, const std::string&) {
            if (item.value("type", std::string{}) != "audio") return;
            if (item.contains("busId") && item["busId"].is_string() &&
                !item["busId"].get<std::string>().empty()) {
                return;
            }
            ++summary.items_to_main;
        });
        if (summary.items_to_main > 0) {
            Logger::warn("legacy project loaded: it carries no bus assignments, "
                         "so all {} item(s) play through the master bus.", summary.items_to_main);
        }
    }

    std::stable_sort(buses_.begin(), buses_.end(), by_order);

    // Aux sends (M1), now that every bus exists and the roles are settled —
    // none of the questions a send has to answer could be asked while the list
    // was still being built. The API refuses an illegal send before it is ever
    // stored, so anything dropped here came off disk: a hand-edited file, or
    // one whose destination bus was deleted by an older build.
    //
    // Dropped and logged rather than repaired. There is no right guess about
    // where a send was meant to go, and inventing one would put show audio
    // somewhere nobody asked for it.
    sanitise_bus_sends_locked(summary);

    if (summary.roles_migrated) {
        Logger::warn("bus roles settled for this document: master = '{}', preview = '{}'",
                     master_bus_locked()->display_name, preview_bus_locked()->display_name);
    }

    // Not a bus fact, counted here because this is the one function every load
    // path runs and the summary it produces is the one thing the operator is
    // shown. The values are LEFT IN the document — they are the seed a user
    // profile reads on first sign-in, and a client with no profile at all
    // still displays them — but save() drops them, so the file quietly changes
    // shape and the operator is entitled to know that before it happens (U4).
    summary.user_prefs_migrated = count_legacy_user_prefs_locked();
    if (summary.user_prefs_migrated > 0) {
        Logger::warn("this document still carries {} value(s) that belong to the person "
                     "rather than the show (theme / playbackKeys / meterMode / "
                     "uiScrollToPlaying); they will be read once and then dropped on save",
                     summary.user_prefs_migrated);
    }

    // Surfaced by the endpoint that triggered the load and broadcast to every
    // other connected client (D12). Overwritten, not accumulated: the summary
    // describes the document that is loaded right now.
    pending_bus_migration_ = summary;
}

// The four values U4 moved out of the document, as they stand in whatever is
// loaded. Caller holds mutex_.
json ProjectState::legacy_user_prefs_locked() const {
    json out = json::object();
    if (document_.contains("theme") && document_["theme"].is_object() &&
        !document_["theme"].empty())
        out["theme"] = document_["theme"];
    // An empty keymap object is not a keymap. Handing one over would count as
    // "something to seed" and consume a person's one migration on nothing.
    if (document_.contains("playbackKeys") && document_["playbackKeys"].is_object() &&
        !document_["playbackKeys"].empty())
        out["playbackKeys"] = document_["playbackKeys"];
    if (document_.contains("settings") && document_["settings"].is_object()) {
        const json& s = document_["settings"];
        if (s.contains("meterMode"))         out["meterMode"]         = s["meterMode"];
        if (s.contains("uiScrollToPlaying")) out["uiScrollToPlaying"] = s["uiScrollToPlaying"];
    }
    return out;
}

int ProjectState::count_legacy_user_prefs_locked() const {
    // Deliberately counts the same keys legacy_user_prefs_locked() hands out,
    // so what the operator is told matches what actually gets migrated. If
    // these two ever disagree, the banner is lying about one of them.
    return static_cast<int>(legacy_user_prefs_locked().size());
}

json ProjectState::legacy_user_prefs() const {
    std::lock_guard lock{mutex_};
    return legacy_user_prefs_locked();
}

// Convert the legacy per-item `deviceOverride` into real buses.
//
// Before buses existed, "play this cue out of the other sound card" was a
// device name written on the item. Each distinct device becomes one bus whose
// output targets that name; because an unmapped logical name resolves back to
// a device of the same name (see OutputMap::resolve), the audio lands exactly
// where it did before. The field is then dropped — a project should carry one
// routing concept, not two.
void ProjectState::migrate_device_overrides_locked(BusMigrationSummary& summary) {
    std::unordered_map<std::string, std::string> device_to_bus;
    int migrated = 0;

    for_each_item(document_, [&](json& item, const std::string&) {
        if (!item.contains("deviceOverride")) return;
        std::string device;
        if (item["deviceOverride"].is_string()) device = item["deviceOverride"].get<std::string>();
        item.erase("deviceOverride");
        if (device.empty()) return;

        // An explicit bus assignment already says where this goes; the legacy
        // field is just stale, so drop it and leave the assignment alone.
        if (item.contains("busId") && item["busId"].is_string() &&
            !item["busId"].get<std::string>().empty()) {
            return;
        }

        auto it = device_to_bus.find(device);
        if (it == device_to_bus.end()) {
            const std::string base = bus_id_from_name(device);
            std::string       id   = base;
            for (int n = 2; ; ++n) {
                bool taken = false;
                for (const auto& b : buses_) if (b.id == id) { taken = true; break; }
                if (!taken) break;
                id = base + "-" + std::to_string(n);
            }
            BusDef d;
            d.id            = id;
            d.display_name  = device;
            d.width         = 2;
            d.output_kind   = BusOutputKind::Output;
            d.output_target = device;
            int max_order = 0;
            for (const auto& b : buses_)
                if (!b.master && !b.preview) max_order = std::max(max_order, b.order);
            d.order = max_order + 1;
            buses_.push_back(d);
            it = device_to_bus.emplace(device, id).first;
        }
        item["busId"] = it->second;
        ++migrated;
    });

    if (migrated > 0) {
        summary.buses_from_device_override = static_cast<int>(device_to_bus.size());
        // Warn, not info: a routing concept was rewritten under the operator.
        Logger::warn("migrated {} item(s) from deviceOverride onto {} bus(es)",
                     migrated, device_to_bus.size());
    }
}

void ProjectState::sanitise_bus_sends_locked(BusMigrationSummary& summary) {
    // In list order, and one send at a time, because the answer to "would this
    // close a loop" depends on the sends already kept. Validating them all
    // against the document as loaded could keep both halves of a cycle: each
    // looks innocent while the other is assumed gone.
    //
    // So: empty every list, then offer each send back one by one and keep the
    // ones that stand. The first send of a mutually-looping pair survives and
    // the second is refused, which is arbitrary but deterministic — the same
    // file always loads the same way, and the operator is told.
    std::vector<std::pair<std::string, std::vector<BusDef::Send>>> proposed;
    proposed.reserve(buses_.size());
    for (auto& b : buses_) {
        if (b.sends.empty()) continue;
        proposed.emplace_back(b.id, std::move(b.sends));
        b.sends.clear();
    }

    const auto find = [&](const std::string& id) -> BusDef* {
        for (auto& b : buses_) if (b.id == id) return &b;
        return nullptr;
    };

    for (auto& [bus_id, list] : proposed) {
        BusDef* src = find(bus_id);
        if (!src) continue;
        for (auto& snd : list) {
            // A second send to the same destination is not two sends; it is
            // the same one written twice, and the engine keys sends by
            // destination anyway. Keep the first.
            const bool dupe = std::any_of(
                src->sends.begin(), src->sends.end(),
                [&](const BusDef::Send& s) { return s.id == snd.id; });
            if (dupe) {
                Logger::warn("bus '{}': dropping a duplicate send to '{}'",
                             src->display_name, snd.id);
                ++summary.sends_dropped;
                continue;
            }
            const auto r = validate_bus_send_locked(bus_id, snd.id);
            if (r != PatchBusResult::Ok) {
                Logger::warn("bus '{}': dropping its send to '{}' — {}",
                             src->display_name, snd.id,
                             r == PatchBusResult::SendUnknownTarget ? "no such bus"
                             : r == PatchBusResult::SendIllegalTarget ? "nothing may feed the Preview bus"
                             : r == PatchBusResult::RefusedPreviewSend ? "the Preview bus cannot send"
                             : "it would close a loop");
                ++summary.sends_dropped;
                continue;
            }
            src->sends.push_back(std::move(snd));
        }
    }

    if (summary.sends_dropped > 0) {
        Logger::warn("{} aux send(s) in this document could not be loaded and were "
                     "dropped; the buses they fed will be quieter than the file intended",
                     summary.sends_dropped);
    }
}

const char* output_kind_name(BusOutputKind k) {
    switch (k) {
        case BusOutputKind::Bus:    return "bus";
        case BusOutputKind::Output: return "output";
        case BusOutputKind::None:   return "none";
    }
    return "bus";   // unreachable; the old default if a kind is ever added
}

json bus_sends_to_json(const BusDef& b) {
    json arr = json::array();
    for (const auto& s : b.sends) {
        arr.push_back(json{
            {"id",      s.id},
            {"levelDb", s.level_db},
            {"tap",     s.pre_fader ? "pre" : "post"},
        });
    }
    return arr;
}

void ProjectState::write_buses_to_document_locked() {
    json arr = json::array();
    for (const auto& b : buses_) {
        const char* kind = output_kind_name(b.output_kind);
        arr.push_back(json{
            {"id",      b.id},
            {"name",    b.display_name},
            {"color",   b.color},
            {"order",   b.order},
            {"width",   b.width},
            {"gainDb",  b.gain_db},
            {"mute",    b.muted},
            {"pan",     b.pan},
            {"master",  b.master},
            {"preview", b.preview},
            {"dsp",     bus_dsp_to_json(b.dsp)},
            {"output",  json{{"type", kind}, {"target", b.output_target}}},
            {"sends",   bus_sends_to_json(b)},
        });
    }
    document_["buses"] = std::move(arr);
    // Version marker for the bus era, deliberately top-level: document_["buses"]
    // stays a bare array so replace_full_document()'s before/after comparison
    // keeps matching on an ordinary save. Nesting the version inside it would
    // change that shape and re-materialise every strip on every save.
    document_["busSchema"] = kBusSchemaVersion;
}

bool ProjectState::allocate_master_pair_locked(audio::MasterChannelIndex& l,
                                               audio::MasterChannelIndex& r) {
    // Reuse a pair handed back by a deleted or rewired bus before growing the
    // monotonic counter, so churn doesn't march into the preview reserve.
    if (!free_master_pairs_.empty()) {
        l = free_master_pairs_.back();
        r = l + 1;
        free_master_pairs_.pop_back();
        return true;
    }
    const audio::MasterChannelIndex bus_width     = engine_.config().master_channels;
    const audio::MasterChannelIndex reserved_base = audio::preview_master_base(bus_width);
    if (next_override_master_ + 1 >= reserved_base) return false;
    l = next_override_master_;
    r = next_override_master_ + 1;
    next_override_master_ += 2;
    return true;
}

void ProjectState::release_master_pair_locked(audio::MasterChannelIndex l) {
    free_master_pairs_.push_back(l);
}

void ProjectState::unwire_bus(BusRouting& routing) {
    if (routing.mixer.empty()) return;
    routing.wired_channels.clear();
    if (!routing.wired_bus_target.empty()) {
        // A bus→bus edge lives entirely on the source strip and holds no
        // master pair of its own, so taking it down is one call. Dropped
        // before anything else so a bus that has just changed kind stops
        // feeding its old destination.
        engine_.unroute_mixer_to_mixer(routing.mixer);
        routing.wired_bus_target.clear();
        if (!routing.reserved_pair && !routing.has_masters) return;
    }
    if (routing.reserved_pair || routing.house_pair) {
        // The preview bus's pair comes back off the strip and the device, but
        // never goes into the pool — it belongs to the headphone output, and
        // handing it to the next direct-out bus would put that bus in the
        // operator's ears. The master bus's house pair (0/1) likewise: it is
        // the engine's own pair, and ensure_default_routing() re-assigns it
        // to the first open device if nothing claims it again.
        engine_.unroute_mixer_from_master(routing.mixer, routing.master_l);
        engine_.unroute_mixer_from_master(routing.mixer, routing.master_r);
        engine_.clear_master_assignment(routing.master_l);
        engine_.clear_master_assignment(routing.master_r);
        routing.reserved_pair = false;
        routing.house_pair    = false;
    } else if (routing.has_masters) {
        engine_.unroute_mixer_from_master(routing.mixer, routing.master_l);
        engine_.unroute_mixer_from_master(routing.mixer, routing.master_r);
        engine_.clear_master_assignment(routing.master_l);
        engine_.clear_master_assignment(routing.master_r);
        std::lock_guard lock{mutex_};
        release_master_pair_locked(routing.master_l);
        routing.has_masters = false;
    }
}

std::size_t ProjectState::rewire_buses_for_output_map() {
    std::vector<BusDef>                         defs;
    std::unordered_map<std::string, BusRouting> routings;
    {
        std::lock_guard lock{mutex_};
        defs     = buses_;
        routings = bus_routings_;
    }

    const auto same = [](const std::vector<OutputMap::Channel>& a,
                         const std::vector<OutputMap::Channel>& b) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (a[i].device != b[i].device || a[i].hw_channel != b[i].hw_channel) return false;
        }
        return true;
    };

    // The device list may be why the operator is here.
    refresh_device_cache();

    std::size_t moved = 0;
    for (const auto& bus : defs) {
        // Bus-kind buses never consult the map, and resolving their target
        // (a bus id) would hit the identity fallback and look like a change
        // on every save.
        if (bus.output_kind != BusOutputKind::Output) continue;

        auto it = routings.find(bus.id);
        if (it == routings.end() || it->second.mixer.empty()) continue;

        // A bus that failed to wire earlier has no recorded resolution, so it
        // compares as changed and gets a retry — which is what you want after
        // the operator has just fixed the map.
        //
        // Asked exactly the way it was wired. Comparing against the plain map
        // would use OutputMap's identity fallback, which no bus gets any more —
        // so every save of the output map would tear a working feed down and
        // build it again. The preview bus is the same call with the default
        // device withheld, which is its one difference.
        const auto resolved = resolve_output_channels(bus.output_target, !bus.preview);
        if (same(resolved, it->second.wired_channels)) continue;

        BusRouting routing = it->second;
        unwire_bus(routing);
        wire_bus(bus, routing);
        {
            std::lock_guard lock{mutex_};
            bus_routings_[bus.id] = routing;
        }
        ++moved;
        Logger::info("output map changed: re-wired bus '{}' -> '{}'",
                     bus.display_name, bus.output_target);
    }
    return moved;
}

audio::StripDspParams ProjectState::dsp_params_for(const BusDef& bus) const {
    audio::StripDspParams p;
    // Parked is out of circuit. A filter left at the end of its travel should
    // be a genuine passthrough, not a 20 Hz section still bending phase across
    // the bottom of the band — which is what "off" has to mean when the knob
    // itself is the only control.
    p.hpf.freq_hz = bus.dsp.hpf.freq_hz > 0.0f ? bus.dsp.hpf.freq_hz : kHpfParkedHz;
    p.hpf.q       = bus.dsp.hpf.q;
    p.hpf.enabled = p.hpf.freq_hz > kHpfParkedHz;

    p.lpf.freq_hz = bus.dsp.lpf.freq_hz > 0.0f ? bus.dsp.lpf.freq_hz : kLpfParkedHz;
    p.lpf.q       = bus.dsp.lpf.q;
    p.lpf.enabled = p.lpf.freq_hz < kLpfParkedHz;

    // A band at 0 dB is an identity whatever its Q, so it is left out of
    // circuit rather than run to achieve nothing. ChannelDsp checks the gain
    // again on its side; this keeps the two honest about the same rule.
    //
    // A bypassed section takes every band out while leaving the parameters
    // untouched, so switching it back in restores exactly what was there.
    for (std::size_t i = 0; i < bus.dsp.eq.size() && i < audio::kEqBands; ++i) {
        const auto& src = bus.dsp.eq[i];
        auto&       dst = p.eq[i];
        dst.freq_hz = src.freq_hz;
        dst.gain_db = src.gain_db;
        dst.q       = src.q;
        dst.slope   = src.slope;
        switch (src.type) {
            case BusEqType::LowShelf:  dst.kind = audio::EqKind::LowShelf;  break;
            case BusEqType::HighShelf: dst.kind = audio::EqKind::HighShelf; break;
            case BusEqType::LowCut:    dst.kind = audio::EqKind::LowCut;    break;
            case BusEqType::HighCut:   dst.kind = audio::EqKind::HighCut;   break;
            case BusEqType::Notch:     dst.kind = audio::EqKind::Notch;     break;
            default:                   dst.kind = audio::EqKind::Bell;      break;
        }
        // eq_band_active() then leaves a flat bell or shelf out of circuit;
        // a cut or notch works at any gain.
        dst.enabled = bus.dsp.eq_enabled && src.on;
    }

    // The gate needs both switches: its own, and the dynamics section's
    // bypass. A ratio of 1 is also a no-op, so it is treated as off rather
    // than run to multiply by one.
    p.gate.enabled      = bus.dsp.dyn_enabled && bus.dsp.gate_on &&
                          bus.dsp.gate.ratio > 1.0f && bus.dsp.gate.range_db < 0.0f;
    p.gate.threshold_db = bus.dsp.gate.threshold_db;
    p.gate.ratio        = bus.dsp.gate.ratio;
    p.gate.range_db     = bus.dsp.gate.range_db;
    p.gate.attack_ms    = bus.dsp.gate.attack_ms;
    p.gate.hold_ms      = bus.dsp.gate.hold_ms;
    p.gate.release_ms   = bus.dsp.gate.release_ms;

    // Same pair of switches for the compressor. A ratio of 1 is a no-op here
    // too — but only if the makeup is also zero, because ratio 1 with makeup is
    // a legitimate way to use this as a plain gain stage, and switching it out
    // from under the operator would silently lose the level they set.
    p.comp.enabled      = bus.dsp.dyn_enabled && bus.dsp.comp_on &&
                          (bus.dsp.comp.ratio > 1.0f || bus.dsp.comp.makeup_db != 0.0f);
    p.comp.threshold_db = bus.dsp.comp.threshold_db;
    p.comp.ratio        = bus.dsp.comp.ratio;
    p.comp.knee_db      = bus.dsp.comp.knee_db;
    p.comp.attack_ms    = bus.dsp.comp.attack_ms;
    p.comp.release_ms   = bus.dsp.comp.release_ms;
    p.comp.makeup_db    = bus.dsp.comp.makeup_db;

    // Width is meaningless on a mono bus — there is no second lane to matrix
    // against — so it is forced to identity rather than left for the render
    // thread to skip. That way a bus narrowed to mono and then rebuilt as mono
    // does not come back wide if it is ever widened again.
    //
    // No dyn_enabled here: the dynamics bypass is a bypass of the two dynamics
    // processors, and width is neither. Its own parked position is its bypass.
    if (bus.width >= 2) {
        p.width.width        = bus.dsp.width.width;
        p.width.bass_mono_hz = bus.dsp.width.bass_mono_hz;
        p.width.bass_mono_q  = bus.dsp.width.bass_mono_q;
    }

    // The mono-sum audition, which is the preview strip's width forced to 0.
    // It overrides whatever width the preview bus is carrying, because the
    // operator pressing MONO wants mono and not "mono times whatever was
    // already set". Last, so nothing above can undo it.
    if (bus.preview && monitor_mono_.load(std::memory_order_relaxed)) {
        p.width.width = 0.0f;
    }
    return p;
}

bool ProjectState::set_monitor_mono(bool on) {
    BusDef def;
    audio::MixerChannelId mixer;
    {
        std::lock_guard lock{mutex_};
        const BusDef* pv = preview_bus_locked();
        if (!pv) return false;
        def   = *pv;
        mixer = mixer_for_bus(pv->id);
    }
    if (mixer.empty()) return false;
    // Set before rebuilding the parameters, since dsp_params_for reads it.
    monitor_mono_.store(on, std::memory_order_relaxed);
    engine_.set_mixer_dsp(mixer, dsp_params_for(def));
    return true;
}

bool ProjectState::set_bus_dsp_live(const std::string& id, const json& dsp) {
    BusDef def;
    audio::MixerChannelId mixer;
    {
        std::lock_guard lock{mutex_};
        const auto bit = std::find_if(buses_.begin(), buses_.end(),
                                      [&](const BusDef& b) { return b.id == id; });
        if (bit == buses_.end()) return false;
        def   = *bit;             // a copy: this is the in-gesture value
        mixer = mixer_for_bus(id);
    }
    if (mixer.empty()) return false;

    // Deliberately not written back to buses_, exactly as pan is not. patch_bus
    // persists the settled value and re-applies the same coefficients.
    merge_bus_dsp(dsp, def.dsp);
    engine_.set_mixer_dsp(mixer, dsp_params_for(def));
    return true;
}

bool ProjectState::set_bus_send_live(const std::string& id, const std::string& send_id,
                                     float level_db) {
    BusDef     def;
    BusRouting routing;
    {
        std::lock_guard lock{mutex_};
        const auto bit = std::find_if(buses_.begin(), buses_.end(),
                                      [&](const BusDef& b) { return b.id == id; });
        if (bit == buses_.end()) return false;
        def = *bit;
        const auto rit = bus_routings_.find(id);
        if (rit == bus_routings_.end()) return false;
        routing = rit->second;
    }
    const auto send = std::find_if(def.sends.begin(), def.sends.end(),
                                   [&](const BusDef::Send& s) { return s.id == send_id; });
    if (send == def.sends.end() || routing.mixer.empty()) return false;
    int  dst_width   = 2;
    bool dst_preview = false;
    const auto dst = resolve_bus_strip(send_id, nullptr, &dst_width, &dst_preview);
    if (dst.empty() || dst_preview) return false;

    // Not written back to buses_, as pan and DSP are not. Re-issuing the send
    // replaces it in place (see wire_bus_sends), so the level moves without
    // a gap, by the same law and clamp patch_bus applies.
    auto gains = bus_to_bus_lane_gains(def, dst_width);
    for (auto& g : gains) g.gain_db += std::clamp(level_db, -120.0f, 12.0f);
    if (!engine_.set_mixer_send_gains_live(routing.mixer, dst, gains)) {
        engine_.route_mixer_send(routing.mixer, dst, send->pre_fader, gains);
    }
    return true;
}

bool ProjectState::set_bus_pan_live(const std::string& id, float pan) {
    BusDef     def;
    BusRouting routing;
    {
        std::lock_guard lock{mutex_};
        const auto bit = std::find_if(buses_.begin(), buses_.end(),
                                      [&](const BusDef& b) { return b.id == id; });
        if (bit == buses_.end()) return false;
        def = *bit;
        const auto rit = bus_routings_.find(id);
        if (rit == bus_routings_.end()) return false;
        routing = rit->second;
    }
    // Deliberately not written back to buses_: this is the in-gesture value.
    // patch_bus persists it on settle and will re-apply the same gains.
    def.pan = std::clamp(pan, -1.0f, 1.0f);
    apply_bus_pan(def, routing);
    return true;
}

audio::MixerChannelId ProjectState::resolve_bus_strip(
        const std::string& bus_id,
        const std::unordered_map<std::string, BusRouting>* strips,
        int* width_out,
        bool* preview_out) const {
    if (bus_id.empty()) return {};
    std::lock_guard lock{mutex_};
    const auto bit = std::find_if(buses_.begin(), buses_.end(),
                                  [&](const BusDef& b) { return b.id == bus_id; });
    if (bit == buses_.end()) return {};
    if (width_out)   *width_out   = bit->width;
    if (preview_out) *preview_out = bit->preview;
    const auto& table = strips ? *strips : bus_routings_;
    const auto  rit   = table.find(bus_id);
    return rit == table.end() ? audio::MixerChannelId{} : rit->second.mixer;
}

std::vector<audio::AudioEngine::MixerLaneGain>
ProjectState::bus_to_bus_lane_gains(const BusDef& src, int dst_width) {
    // Exactly the laws the mixer→master sends use (D8), with the destination
    // strip's lanes standing in for the master pair: a mono source is PANNED
    // across the destination's two lanes on the constant-power law, a stereo
    // source is BALANCED lane-for-lane, and a stereo source arriving at a mono
    // destination folds at kDefaultDownmixDb. No new law.
    using LG = audio::AudioEngine::MixerLaneGain;
    if (src.width >= 2 && dst_width < 2) {
        return {LG{0, 0, audio::kDefaultDownmixDb}, LG{1, 0, audio::kDefaultDownmixDb}};
    }
    if (src.width < 2 && dst_width < 2) {
        // One lane into one lane: nothing to place, so nothing to trim.
        return {LG{0, 0, 0.0f}};
    }
    const auto g = src.width >= 2 ? audio::balance_gains_db(src.pan)
                                  : audio::pan_gains_db(src.pan);
    const audio::ChannelIndex lane_r = src.width >= 2 ? 1 : 0;
    return {LG{0, 0, g.left}, LG{lane_r, 1, g.right}};
}

void ProjectState::apply_bus_pan(const BusDef& bus, const BusRouting& routing,
                                 const std::unordered_map<std::string, BusRouting>* strips) {
    if (routing.mixer.empty()) return;

    // The strip needs its own copy: the PFL tap is taken upstream of the sends
    // below, so it places the signal itself to stay post-pan. Without this a
    // panned mono bus would sit dead centre in the phones.
    engine_.set_mixer_pan(routing.mixer, bus.pan);

    // One knob, two laws. A mono bus is PANNED — lane 0 is placed between the
    // destination's lanes on the constant-power law (§2.5.3). A stereo bus is
    // BALANCED — its own two lanes are trimmed against each other, and that
    // law only ever attenuates, so correcting a lopsided mix cannot push the
    // loud side up into the limiter. Both end up as the same two send gains.
    const auto g = bus.width >= 2 ? audio::balance_gains_db(bus.pan)
                                  : audio::pan_gains_db(bus.pan);

    // ...and two source lanes, or one twice. A stereo bus keeps its own L and R
    // and only has their gains trimmed; a mono bus sends lane 0 to both sides,
    // which is what "placing" it means when there is only one of it.
    const audio::ChannelIndex lane_l = 0;
    const audio::ChannelIndex lane_r = bus.width >= 2 ? 1 : 0;

    if (bus.output_kind == BusOutputKind::Bus) {
        // Nothing was wired — an unknown or unresolvable destination — so
        // there is no send to move. wire_bus has already said why.
        if (routing.wired_bus_target.empty()) return;
        int dst_width = 2;
        const auto dst = resolve_bus_strip(routing.wired_bus_target, strips, &dst_width);
        if (dst.empty()) return;
        // Routing again replaces the send in place (D5), exactly as
        // route_mixer_to_master does — so a pan drag re-issues gains rather
        // than tearing the edge down and dropping audio.
        engine_.route_mixer_to_mixer(routing.mixer, dst,
                                     bus_to_bus_lane_gains(bus, dst_width));
        return;
    }

    // Output-kind, on a pool pair or the house pair. The preview bus's
    // reserved pair is wired lane-for-lane by wire_preview_bus and does not
    // pan: it holds no pair in this sense, so it returns here with only the
    // strip's own pan set (which is what places its PFL taps).
    if (bus.output_kind != BusOutputKind::Output) return;
    if (!routing.has_masters && !routing.house_pair) return;
    if (outputs_.resolve(bus.output_target).size() < 2) return;

    engine_.route_mixer_to_master(routing.mixer, routing.master_l, g.left,  lane_l);
    engine_.route_mixer_to_master(routing.mixer, routing.master_r, g.right, lane_r);
}

void ProjectState::wire_bus_sends(const BusDef& bus, BusRouting& routing,
                                  const std::unordered_map<std::string, BusRouting>* strips) {
    if (routing.mixer.empty()) return;

    std::vector<std::string> now;
    now.reserve(bus.sends.size());
    for (const auto& s : bus.sends) {
        int  dst_width   = 2;
        bool dst_preview = false;
        const auto dst = resolve_bus_strip(s.id, strips, &dst_width, &dst_preview);
        // Both of these are refused by the API and by the load sanitiser, so
        // reaching them means a strip went away underneath a send that was
        // legal when it was made. Silent, named, and left in the document —
        // the destination may come back with the next project load.
        if (dst_preview) {
            Logger::warn("bus '{}': send to '{}' is the preview bus and cannot be fed; "
                         "leaving it silent", bus.display_name, s.id);
            continue;
        }
        if (dst.empty()) {
            Logger::warn("bus '{}': send to '{}' has no strip; leaving it silent",
                         bus.display_name, s.id);
            continue;
        }
        // The send lands in the destination by exactly the law its output
        // would (D8): width-aware pan/balance, with the 2->1 fold where the
        // destination is mono. The send's own level rides on top of that, so a
        // send at 0 dB is the same signal the output edge would carry and the
        // two cannot drift apart as the pan law is refined.
        auto gains = bus_to_bus_lane_gains(bus, dst_width);
        for (auto& g : gains) g.gain_db += s.level_db;
        engine_.route_mixer_send(routing.mixer, dst, s.pre_fader, gains);
        now.push_back(s.id);
    }

    // Only what is no longer wanted comes down. Everything still in the list
    // was re-issued above, which replaces it in place rather than tearing the
    // edge down — so a level drag does not gap the foldback it is adjusting.
    for (const auto& gone : routing.wired_sends) {
        if (std::find(now.begin(), now.end(), gone) != now.end()) continue;
        int dst_width = 2;
        const auto dst = resolve_bus_strip(gone, strips, &dst_width);
        if (!dst.empty()) engine_.unroute_mixer_send(routing.mixer, dst);
    }
    routing.wired_sends = std::move(now);
}

void ProjectState::wire_bus(const BusDef& bus, BusRouting& routing,
                            const std::unordered_map<std::string, BusRouting>* strips) {
    if (routing.mixer.empty()) return;

    // Sends first, and outside everything below, because a send has nothing to
    // do with where the bus's own output goes: an Output-kind bus feeding the
    // house can still send to a foldback bus. Doing it here rather than at the
    // end also means every one of the branches below is free to return early,
    // as several of them do when a destination cannot be resolved.
    wire_bus_sends(bus, routing, strips);

    // Only the Output branch below consults the map; anything else is wired
    // from nothing the map can change, so it records no resolution.
    routing.wired_channels.clear();
    routing.wired_bus_target.clear();

    // No output at all: the sends above are the whole of this bus's wiring.
    // Nothing further to do, and deliberately nothing to warn about — a bus
    // with no output is a choice, not a fault. Whether it is AUDIBLE is a
    // different question, and `bound` answers it by following the sends.
    if (bus.output_kind == BusOutputKind::None) return;

    if (bus.output_kind == BusOutputKind::Bus) {
        // The API refuses an illegal or looping destination before it is ever
        // stored (D6), so anything that gets here is either legal or came off
        // disk in a document nobody validated. A destination that no longer
        // exists leaves the bus valid and silent rather than failing the load,
        // and a loop that was hand-edited into the document is dropped at
        // topology build, so neither can reach the render thread.
        int  dst_width   = 2;
        bool dst_preview = false;
        const auto dst = resolve_bus_strip(bus.output_target, strips, &dst_width, &dst_preview);
        if (dst_preview) {
            // Only a document that was hand-edited gets here: the API refuses
            // the preview bus as a destination (D25) — feeding it would put
            // the house mix in the operator's headphones.
            Logger::warn("bus '{}': output bus '{}' is the preview bus and cannot be "
                         "fed; leaving it silent", bus.display_name, bus.output_target);
            return;
        }
        if (dst.empty()) {
            Logger::warn("bus '{}': output bus '{}' does not exist or has no strip; "
                         "leaving it silent", bus.display_name, bus.output_target);
            return;
        }
        routing.wired_bus_target = bus.output_target;
        // One call for both widths: the lane gains carry the pan/balance law
        // and the 2→1 fold (D8). At centre a stereo bus is unity on both
        // lanes — the straight-through wiring "to master" used to hard-code.
        apply_bus_pan(bus, routing, strips);
        Logger::info("bus '{}' -> bus '{}'", bus.display_name, bus.output_target);
        return;
    }

    // The preview bus is wired differently enough to be its own function:
    // the reserved master pair, and no fallback to the default device, ever.
    if (bus.preview) {
        wire_preview_bus(bus, routing);
        return;
    }

    // The master bus is the house (D27): its output sits on masters 0/1,
    // which the engine's own default routing, the house meters, the seam
    // detector and the clock-device rule (D15) all read. Never a pool pair.
    // Claimed before resolving, like the preview bus's reserved pair, so an
    // unresolvable target still reports the pair it owns rather than none.
    if (bus.master) {
        routing.master_l   = 0;
        routing.master_r   = 1;
        routing.house_pair = true;
        if (routing.has_masters) {
            // It held a pool pair as an ordinary bus before the role landed
            // on it; that pair goes back.
            std::lock_guard lock{mutex_};
            release_master_pair_locked(routing.master_l);
            routing.has_masters = false;
        }
    }

    // What "FOH" means on this machine. Main Out unmapped is the default
    // device; any other unmapped name is a device name only if that device is
    // present, and otherwise nothing — see resolve_output_channels() for why
    // silence rather than the default device is the safe answer.
    const auto channels = resolve_output_channels(bus.output_target, true);
    if (channels.empty()) {
        Logger::warn("bus '{}': output '{}' is not in the output map and names no present "
                     "device, so it is silent — map it or point the bus somewhere else",
                     bus.display_name, bus.output_target);
        return;
    }
    routing.wired_channels = channels;

    if (!routing.has_masters && !routing.house_pair) {
        std::lock_guard lock{mutex_};
        if (!allocate_master_pair_locked(routing.master_l, routing.master_r)) {
            Logger::error("bus '{}': out of master channels; leaving it silent",
                          bus.display_name);
            return;
        }
        routing.has_masters = true;
    }

    // One master channel per physical output channel, up to the stereo cap.
    const std::size_t used = std::min<std::size_t>(channels.size(), 2);
    const audio::MasterChannelIndex masters[2] = {routing.master_l, routing.master_r};
    for (std::size_t i = 0; i < used; ++i) {
        const auto dev = engine_.open_device_by_name(channels[i].device);
        if (dev.empty()) {
            Logger::warn("bus '{}': could not open device '{}'",
                         bus.display_name, channels[i].device);
            continue;
        }
        engine_.assign_master_to_device(masters[i], dev, channels[i].hw_channel);
    }

    if (bus.width >= 2 && used >= 2) {
        // Balance rides on these two sends, exactly as pan does on the mono
        // branch below. At centre it is unity on both, which is the
        // straight-through wiring this used to hard-code.
        apply_bus_pan(bus, routing);
    } else if (bus.width >= 2) {
        // Stereo bus folded into a mono output: both lanes at the pan law, as
        // ONE send. A strip has one send per master, so routing the lanes one
        // at a time left only the second, and the left side was never heard.
        engine_.route_mixer_to_master(routing.mixer, routing.master_l,
                                      audio::kDefaultDownmixDb, audio::kAllMixerLanes);
    } else if (used >= 2) {
        // Mono bus placed across a stereo output by the same pan law.
        apply_bus_pan(bus, routing);
    } else {
        engine_.route_mixer_to_master(routing.mixer, routing.master_l, 0.0f, 0);
    }

    Logger::info("bus '{}' -> output '{}' (masters {}/{}{}{})",
                 bus.display_name, bus.output_target,
                 routing.master_l, routing.master_r,
                 routing.house_pair ? ", the house pair" : "",
                 outputs_.has(bus.output_target)          ? ""
                 : bus.output_target == kMainOutputName   ? ", unmapped: default device"
                                                          : ", unmapped: name used as device");
}

std::vector<OutputMap::Channel> ProjectState::resolve_output_channels(
        const std::string& logical_name, bool allow_default_device) const {
    std::lock_guard lock{mutex_};
    return resolve_output_channels_locked(logical_name, allow_default_device);
}

std::vector<OutputMap::Channel> ProjectState::resolve_output_channels_locked(
        const std::string& logical_name, bool allow_default_device) const {
    // A real mapping wins. That is the portable answer, and what the whole
    // logical-output model exists to make the normal case — but only the
    // channels whose device is actually here, under the name it has here.
    // A mapped channel on an absent device used to be handed to
    // open_device_by_name() as-is, which opened the DEFAULT device instead:
    // a stale entry played the bus into the house while reporting bound.
    if (outputs_.has(logical_name)) {
        std::vector<OutputMap::Channel> present;
        for (const auto& ch : outputs_.resolve(logical_name)) {
            if (ch.device.empty()) { present.push_back(ch); continue; }
            const auto real = present_device_locked(ch.device);
            if (real.empty()) continue;
            present.push_back(OutputMap::Channel{real, ch.hw_channel});
        }
        return present;
    }
    // An empty name is nothing, and the built-in Preview Out is silence
    // unmapped (D26) whichever bus asks.
    if (logical_name.empty() || logical_name == kPreviewOutputName) return {};
    // Main Out unmapped is the platform default device — an empty device name
    // is what open_device_by_name() opens as the default — so a fresh install
    // makes sound with no configuration. Withheld from the preview bus, where
    // reaching the default device means the house, and the house is where PFL
    // must never arrive.
    if (logical_name == kMainOutputName)
        return allow_default_device ? std::vector<OutputMap::Channel>{
                   OutputMap::Channel{"", 0}, OutputMap::Channel{"", 1}}
                                    : std::vector<OutputMap::Channel>{};
    // Otherwise a device name — which is what a strip pick and the legacy
    // deviceOverride / previewDevice migrations produce — but ONLY if that
    // device is actually here.
    //
    // This is the clause that stops a travelling show going to the wrong
    // place. OutputMap::resolve()'s identity fallback would hand a name this
    // machine cannot match to open_device_by_name(), which falls back to the
    // DEFAULT device: a sub-mix bus in a project opened at another venue used
    // to land in the house rather than going quiet. It is the same rule the
    // preview bus has always had, now applied to every hardware output.
    const auto real = present_device_locked(logical_name);
    if (real.empty()) return {};
    return {OutputMap::Channel{real, 0}, OutputMap::Channel{real, 1}};
}

void ProjectState::wire_preview_bus(const BusDef& bus, BusRouting& routing) {
    // The preview bus owns the master pair the engine reserves at the top of
    // the bus, so PFL from the mixer and pre-listen from the playlist arrive
    // in the same headphones, under the same fader, on the same meter. It is
    // never drawn from the general pool — allocate_master_pair_locked stops
    // below it precisely so nothing else can land here.
    const audio::MasterChannelIndex l =
        audio::preview_master_base(engine_.config().master_channels);
    if (routing.has_masters) {
        // It held a pool pair as an ordinary bus before the role landed on
        // it; that pair goes back.
        std::lock_guard lock{mutex_};
        release_master_pair_locked(routing.master_l);
        routing.has_masters = false;
    }
    routing.master_l      = l;
    routing.master_r      = l + 1;
    routing.has_masters   = false;   // not ours to pool
    routing.reserved_pair = true;

    const auto channels = resolve_output_channels(bus.output_target, false);
    if (channels.empty()) {
        // Valid and silent, per §7.5. The default device is withheld here even
        // for Main Out — see resolve_output_channels.
        Logger::warn("bus '{}' (preview): no headphone output on this machine "
                     "('{}' is not in the output map and names no present device), "
                     "so PFL and pre-listen are silent",
                     bus.display_name, bus.output_target);
        return;
    }
    routing.wired_channels = channels;

    const audio::MasterChannelIndex masters[2] = {routing.master_l, routing.master_r};
    const std::size_t used = std::min<std::size_t>(channels.size(), 2);
    for (std::size_t i = 0; i < used; ++i) {
        const auto dev = engine_.open_device_by_name(channels[i].device);
        if (dev.empty()) {
            Logger::warn("bus '{}' (preview): could not open device '{}'",
                         bus.display_name, channels[i].device);
            continue;
        }
        engine_.assign_master_to_device(masters[i], dev, channels[i].hw_channel);
    }

    if (used >= 2) {
        engine_.route_mixer_to_master(routing.mixer, routing.master_l, 0.0f, 0);
        engine_.route_mixer_to_master(routing.mixer, routing.master_r, 0.0f, 1);
    } else {
        // A one-channel headphone output: fold both lanes into it rather than
        // dropping one side of everything being auditioned. One send for both,
        // as in wire_bus.
        engine_.route_mixer_to_master(routing.mixer, routing.master_l,
                                      audio::kDefaultDownmixDb, audio::kAllMixerLanes);
    }

    Logger::info("bus '{}' (preview) -> '{}' on the reserved pair (masters {}/{}){}",
                 bus.display_name, channels[0].device, routing.master_l, routing.master_r,
                 outputs_.has(bus.output_target) ? "" : ", unmapped: name used as device");
}

void ProjectState::refresh_device_cache() {
    // Enumeration opens a backend context, so it runs here — control thread,
    // no locks held — and the result is what list_buses() consults.
    std::vector<std::string> names;
    for (const auto& d : engine_.enumerate_devices()) names.push_back(d.display_name);
    std::lock_guard lock{mutex_};
    known_devices_ = std::move(names);
}

std::string ProjectState::present_device_locked(const std::string& name) const {
    if (name.empty()) return {};
    for (const auto& d : known_devices_) if (d == name) return d;
    // Not exactly here: the same device under a renumbered name counts, as
    // long as the normalised form picks out exactly one.
    const auto want = audio::normalise_device_name(name);
    std::string found;
    int matches = 0;
    for (const auto& d : known_devices_) {
        if (audio::normalise_device_name(d) == want) { found = d; ++matches; }
    }
    return matches == 1 ? found : std::string{};
}

void ProjectState::materialise_buses() {
    std::vector<BusDef>                         defs;
    std::unordered_map<std::string, BusRouting> previous;
    {
        std::lock_guard lock{mutex_};
        defs = buses_;
        // Copy rather than move, and leave bus_routings_ in place. Everything
        // below runs with mutex_ released — it makes engine calls and can open
        // devices — so emptying the table here would publish a state where
        // every bus exists but reports no strip. A GET /api/buses landing in
        // that window returned exactly that, and the mixer, which hides buses
        // without a strip, showed an empty rail until it was remounted. The
        // table is swapped once, at the end, instead.
        previous = bus_routings_;
        // A fresh project starts from a clean pool: every pair the outgoing
        // one held is about to be torn down wholesale.
        //
        // The allocator is rewound with it. Clearing the pool alone abandoned
        // every pair the outgoing project held — open enough projects in one
        // session and the counter walks up into the preview reserve and the
        // next direct-out bus has nowhere to go. Same leak §1.2 described for
        // device_routings_, and visible here as the pair index climbing by two
        // on every reload.
        //
        // The LTC feed holds a pair out of that same pool, so it has to come
        // down BEFORE the rewind — otherwise the allocator hands its channels
        // to a bus while timecode is still assigned to them, and the LTC
        // squeal appears in that bus's output. Whoever asks for it next
        // rebuilds it: every caller here is followed by an
        // apply_ltc_output_routing(), or by the mirror's Phase 2.5, which is
        // the same call under another name.
        release_ltc_routing_locked();
        free_master_pairs_.clear();
        next_override_master_ = kFirstOverrideMaster;
    }

    // Strips from the outgoing project are ours to clean up; nothing else
    // tracks them, exactly as with device_routings_. The reserved pair and
    // the house pair come off the device too: the incoming project's holders
    // assign them afresh, and a stale assignment would keep the old device
    // in the operator's ears, or as the clock, until they did.
    for (auto& [_, r] : previous) {
        if (!r.mixer.empty()) engine_.remove_mixer_channel(r.mixer);
        if (r.has_masters || r.reserved_pair || r.house_pair) {
            engine_.clear_master_assignment(r.master_l);
            engine_.clear_master_assignment(r.master_r);
        }
    }

    // `bound` for a bus naming a device is decided against this list (D26).
    refresh_device_cache();

    // Two passes. A Bus-kind bus is wired to another bus's STRIP, and the
    // document says nothing about the order buses appear in, so every strip
    // has to exist before any edge is drawn — otherwise a bus that feeds one
    // defined below it would resolve to nothing and come up silent.
    std::unordered_map<std::string, BusRouting> created;
    for (const auto& b : defs) {
        BusRouting r;
        r.mixer = engine_.create_mixer_channel(b.display_name);
        if (r.mixer.empty()) {
            Logger::error("materialise_buses: no strip available for bus '{}'", b.display_name);
            continue;
        }
        if (auto* m = engine_.find_mixer_channel(r.mixer)) {
            m->set_gain_db(b.gain_db);
            m->set_mute(b.muted);
            // Width so PFL can place this strip in the monitor; never PFL,
            // because a project does not carry what the operator is listening
            // to and a stale flag would be signal in the phones with nothing
            // on screen to explain it.
            m->set_width(static_cast<audio::ChannelCount>(b.width));
            m->set_pan(b.pan);
            m->set_pfl(false);
            m->dsp().set_params(dsp_params_for(b));
        }
        created[b.id] = r;
    }

    // Pass two: every strip now exists, so a bus→bus edge can resolve. The
    // strips built above are handed to wire_bus explicitly — bus_routings_
    // still names the outgoing project's strips, which are already gone.
    for (const auto& b : defs) {
        auto it = created.find(b.id);
        if (it == created.end()) continue;
        wire_bus(b, it->second, &created);
        // Everything PFL'd taps the preview strip. Nominated after wiring so
        // the engine never sees a monitor that is not yet connected to
        // anything. The master strip is where the engine parks a cue that
        // has no route (D27).
        if (b.preview) engine_.set_monitor_mixer(it->second.mixer);
        if (b.master)  engine_.set_master_mixer(it->second.mixer);
    }

    {
        // One swap: the table goes straight from the outgoing routings to the
        // new ones and is never observed empty in between. Readers in the gap
        // above see the old strip ids, which are stale for a moment rather
        // than absent — a meter reads silent and self-corrects, where a
        // missing id made the whole bus disappear.
        std::lock_guard lock{mutex_};
        bus_routings_ = std::move(created);
    }
    Logger::info("materialise_buses: {} bus(es) live", defs.size());
}

// ---------------------------------------------------------------------------
// Bus mutation. Each of these updates document_["buses"] so the change is
// saved, and touches only the affected strip so unrelated buses keep playing.
// ---------------------------------------------------------------------------
ProjectState::PatchBusResult ProjectState::validate_bus_output_locked(
        const std::string& source_id,
        BusOutputKind kind,
        const std::string& target) const {
    const auto find = [&](const std::string& id) -> const BusDef* {
        for (const auto& b : buses_) if (b.id == id) return &b;
        return nullptr;
    };
    // The role holders send to outputs (D25). The preview bus carries PFL:
    // sending it anywhere but hardware would put every PFL'd channel
    // somewhere the audience can hear it — one click, live, which is the
    // failure mode PFL was chosen over solo to avoid (§2.4). The master bus
    // IS the house; a house that feeds a bus is not a house.
    if (const BusDef* src = source_id.empty() ? nullptr : find(source_id)) {
        if (kind == BusOutputKind::Bus) {
            if (src->preview) return PatchBusResult::RefusedPreviewToBus;
            if (src->master)  return PatchBusResult::RefusedMasterToBus;
        }
        // Neither role holder may have NO output. The master bus IS the house
        // and the preview bus IS the phones; a role holder that goes nowhere
        // is not a quiet bus, it is a desk with no house or no headphones.
        // Sends do not rescue it either — D27 gives the master bus the house
        // pair specifically, and a copy at some level somewhere else is not
        // that. Reported as the role rule it is, so the operator is told they
        // must move the role first rather than that the output is malformed.
        if (kind == BusOutputKind::None && (src->preview || src->master))
            return PatchBusResult::RoleNeedsOutput;
    }
    if (kind != BusOutputKind::Bus) return PatchBusResult::Ok;

    const BusDef* dst = find(target);
    if (!dst) return PatchBusResult::UnknownTarget;
    // D25: nothing may feed the preview bus. The master bus may be fed — that
    // is how a sub-mix reaches the house.
    if (dst->preview) return PatchBusResult::IllegalTarget;

    // Can the destination already reach the source? Then this edge closes the
    // loop. A bus routed into itself is the same question answered on the
    // first step, which is why self is not a separate case.
    //
    // This used to be a linear walk of the output chain, which was exact while
    // a bus had exactly one output and no other way to pass audio on. Aux
    // sends (M1) make the graph a DAG, and a cycle can now run through a send:
    // A sends to B, then B is given A as its output, and the linear walk along
    // outputs from A never meets B. bus_reaches_locked follows both.
    if (!source_id.empty() && bus_reaches_locked(target, source_id))
        return PatchBusResult::Cycle;
    return PatchBusResult::Ok;
}

bool ProjectState::bus_reaches_locked(const std::string& from,
                                      const std::string& to) const {
    // Every edge that carries audio counts, whichever kind it is: a bus's
    // output and each of its sends are both summed into the destination's
    // accumulator before that strip renders, so both constrain the render
    // order and both can close a loop. A send at -60 dB still closes one.
    if (from == to) return true;
    std::unordered_set<std::string> seen;
    std::vector<std::string>        stack{from};
    seen.insert(from);
    while (!stack.empty()) {
        const std::string cur = std::move(stack.back());
        stack.pop_back();
        const BusDef* b = nullptr;
        for (const auto& x : buses_) if (x.id == cur) { b = &x; break; }
        if (!b) continue;                       // a destination that went away
        const auto step = [&](const std::string& next) {
            if (next.empty()) return false;
            if (next == to) return true;
            if (seen.insert(next).second) stack.push_back(next);
            return false;
        };
        if (b->output_kind == BusOutputKind::Bus && step(b->output_target)) return true;
        for (const auto& s : b->sends) if (step(s.id)) return true;
    }
    // `seen` bounds this: every bus is expanded at most once, so a graph that
    // already loops terminates rather than spinning. No hop cap needed.
    return false;
}

ProjectState::PatchBusResult ProjectState::validate_bus_send_locked(
        const std::string& source_id, const std::string& target) const {
    const auto find = [&](const std::string& id) -> const BusDef* {
        for (const auto& b : buses_) if (b.id == id) return &b;
        return nullptr;
    };
    if (!source_id.empty() && source_id == target) return PatchBusResult::SendCycle;

    // The preview bus may not SEND either, for the reason it may not be routed
    // (§2.4): its content is every PFL'd channel, and a send is still a path
    // into the house. A tapped copy at -20 dB is PFL in the house quietly.
    if (const BusDef* src = source_id.empty() ? nullptr : find(source_id)) {
        if (src->preview) return PatchBusResult::RefusedPreviewSend;
        // The MASTER bus may send, and deliberately — settled with the user
        // 2026-09-27. A record, broadcast or delay-tower feed off the house is
        // ordinary practice, and D27 gives the master bus the house pair
        // regardless of what else it feeds. This is the one rule sends do not
        // share with outputs, which is why they have their own validator.
    }

    const BusDef* dst = find(target);
    if (!dst) return PatchBusResult::SendUnknownTarget;
    // D25 again, and the harder direction: nothing may feed the preview bus.
    // PFL is how a bus is auditioned; a send into preview would put show audio
    // under the operator's headphones permanently.
    if (dst->preview) return PatchBusResult::SendIllegalTarget;

    if (!source_id.empty() && bus_reaches_locked(target, source_id))
        return PatchBusResult::SendCycle;
    return PatchBusResult::Ok;
}

bool ProjectState::bus_reaches_hardware_locked(const std::string& bus_id) const {
    // D10: does anything this bus produces reach hardware? A submix is bound
    // exactly when something downstream of it is.
    //
    // A SEARCH, not a walk, since M1. It used to follow the output chain to
    // its one terminal, which was the whole story while that was a bus's only
    // way onward. Now a bus can have no output at all and still be perfectly
    // audible through a post-fader send into the house — and reporting THAT
    // as unbound would put "this bus never reaches the master, so it is
    // silent" on a bus the room can hear, which is how operators learn to
    // ignore a warning and take the true ones with it.
    //
    // Both tap points count. A pre-fader send carries audio whatever the
    // fader is doing, so it binds the bus just as completely.
    std::unordered_set<std::string> seen;
    std::vector<std::string>        stack{bus_id};
    seen.insert(bus_id);
    while (!stack.empty()) {
        const std::string cur = std::move(stack.back());
        stack.pop_back();
        const BusDef* def = nullptr;
        for (const auto& b : buses_) if (b.id == cur) { def = &b; break; }
        if (!def) continue;                     // a destination that went away

        if (def->output_kind == BusOutputKind::Output) {
            // The preview bus keeps the strict rule: bound only when it
            // actually resolved to channels, because it never falls back to
            // the default device. Every other bus is bound when its target is
            // mapped, is the built-in Main Out (the default device), or names
            // a device that is present (D26).
            if (def->preview) {
                const auto rit = bus_routings_.find(def->id);
                if (rit != bus_routings_.end() && !rit->second.wired_channels.empty())
                    return true;
            } else if (!resolve_output_channels_locked(def->output_target, true).empty()) {
                // Resolved exactly as wiring will: a mapped output is bound
                // only if one of its devices is here — reporting a mapping to
                // an absent device as bound is what hid the default-device
                // leak.
                return true;
            }
            // Falls through: an output that resolves to nothing is a dead end
            // for this path, but the bus's sends still carry audio onward.
        } else if (def->output_kind == BusOutputKind::Bus &&
                   !def->output_target.empty() &&
                   seen.insert(def->output_target).second) {
            stack.push_back(def->output_target);
        }
        for (const auto& s : def->sends)
            if (seen.insert(s.id).second) stack.push_back(s.id);
    }
    // `seen` bounds this, so a hand-edited loop terminates rather than
    // spinning — and a loop that reaches no output reaches no hardware.
    return false;
}

std::optional<BusDef> ProjectState::create_bus(const json& spec, PatchBusResult* why) {
    if (why) *why = PatchBusResult::Ok;
    BusDef d;
    d.display_name = spec.value("name", std::string{"Bus"});
    d.color        = spec.value("color", std::string{});
    d.width        = std::clamp(spec.value("width", 2), 1, 2);
    d.gain_db      = spec.value("gainDb", 0.0f);
    d.muted        = spec.value("mute", false);
    d.pan          = std::clamp(spec.value("pan", 0.0f), -1.0f, 1.0f);
    ParsedOutput out;
    if (spec.contains("output") && spec["output"].is_object()) {
        out = parse_output_spec(spec["output"]);
    } else {
        out.legacy_master = true;   // no output = into the house, as ever
    }
    d.output_kind   = out.kind;
    d.output_target = out.target;

    {
        std::lock_guard lock{mutex_};
        // The retired kind (D25): "master" means a bus→bus send into the bus
        // carrying the master role. Warned, because a controller still
        // sending it is working against the round-1 protocol.
        if (out.legacy_master) {
            d.output_target = master_bus_id_locked();
            if (spec.contains("output")) {
                Logger::warn("create_bus: output.type \"master\" is retired; routing '{}' to "
                             "the master bus '{}' instead", d.display_name, d.output_target);
            }
        }
        // Validated before the bus exists, so a refused output leaves nothing
        // behind. The source id is empty because there is no source yet —
        // which also means a new bus cannot close a loop: nothing points at it.
        const auto v = validate_bus_output_locked({}, d.output_kind, d.output_target);
        if (v != PatchBusResult::Ok) {
            if (why) *why = v;
            Logger::warn("create_bus: refusing '{}' -> bus '{}'",
                         d.display_name, d.output_target);
            return std::nullopt;
        }
        const std::string base = bus_id_from_name(d.display_name);
        std::string       id   = base;
        for (int n = 2; ; ++n) {
            bool taken = false;
            for (const auto& b : buses_) if (b.id == id) { taken = true; break; }
            if (!taken) break;
            id = base + "-" + std::to_string(n);
        }
        d.id = id;
        // New buses land at the end of the rail; the role holders are pinned
        // on the surface and deliberately sort last.
        int max_order = 0;
        for (const auto& b : buses_)
            if (!b.master && !b.preview) max_order = std::max(max_order, b.order);
        d.order = spec.value("order", max_order + 1);
        buses_.push_back(d);
        std::stable_sort(buses_.begin(), buses_.end(),
                         [](const BusDef& a, const BusDef& b) { return a.order < b.order; });
        write_buses_to_document_locked();
    }

    BusRouting r;
    r.mixer = engine_.create_mixer_channel(d.display_name);
    if (r.mixer.empty()) {
        Logger::error("create_bus: no strip available for '{}'", d.display_name);
        std::lock_guard lock{mutex_};
        buses_.erase(std::remove_if(buses_.begin(), buses_.end(),
                                    [&](const BusDef& b) { return b.id == d.id; }),
                     buses_.end());
        write_buses_to_document_locked();
        return std::nullopt;
    }
    if (auto* m = engine_.find_mixer_channel(r.mixer)) {
        m->set_gain_db(d.gain_db);
        m->set_mute(d.muted);
        m->set_width(static_cast<audio::ChannelCount>(d.width));
        m->set_pan(d.pan);
        m->dsp().set_params(dsp_params_for(d));
    }
    if (d.output_kind == BusOutputKind::Output) refresh_device_cache();
    wire_bus(d, r);
    {
        std::lock_guard lock{mutex_};
        bus_routings_[d.id] = r;
    }
    Logger::info("create_bus: '{}' ({})", d.display_name, d.id);
    return d;
}

namespace {
// Where a bus patch writes, as JSON pointers: objects are walked into, and
// anything else (a level, a flag, the whole sends list) is one place.
void patch_leaves(const json& patch, const json::json_pointer& at,
                  std::vector<json::json_pointer>& out) {
    if (!patch.is_object()) { out.push_back(at); return; }
    for (const auto& [key, value] : patch.items()) patch_leaves(value, at / key, out);
}

// Whether two pointers are the same place, or one lies inside the other.
bool pointers_overlap(const std::string& a, const std::string& b) {
    const auto inside = [](const std::string& in, const std::string& of) {
        return in.size() > of.size() && in.compare(0, of.size(), of) == 0 && in[of.size()] == '/';
    };
    return a == b || inside(a, b) || inside(b, a);
}
} // namespace

ProjectState::PatchBusResult ProjectState::patch_bus(const std::string& id,
                                                     const json& patch,
                                                     std::string* materialised_output) {
    const PatchBusResult r = apply_bus_patch(id, patch, materialised_output);
    if (r != PatchBusResult::Ok || !patch.is_object()) return r;
    // The operator set these, so they are the show's again: saved as they are,
    // whatever an event did to them before.
    std::vector<json::json_pointer> leaves;
    patch_leaves(patch, json::json_pointer{}, leaves);
    std::lock_guard lock{mutex_};
    const auto it = event_bus_overrides_.find(id);
    if (it == event_bus_overrides_.end()) return r;
    for (const auto& leaf : leaves) {
        const std::string set = leaf.to_string();
        for (auto o = it->second.begin(); o != it->second.end();)
            o = pointers_overlap(o->first, set) ? it->second.erase(o) : std::next(o);
    }
    if (it->second.empty()) event_bus_overrides_.erase(it);
    return r;
}

ProjectState::PatchBusResult ProjectState::patch_bus_from_event(const std::string& id,
                                                                const json& patch) {
    std::vector<json::json_pointer> leaves;
    if (patch.is_object()) patch_leaves(patch, json::json_pointer{}, leaves);
    std::vector<std::string> recorded;
    {
        std::lock_guard lock{mutex_};
        const json* bus = nullptr;
        if (document_.contains("buses") && document_["buses"].is_array())
            for (const auto& b : document_["buses"])
                if (b.is_object() && b.value("id", std::string{}) == id) { bus = &b; break; }
        if (bus) {
            auto& overrides = event_bus_overrides_[id];
            for (const auto& leaf : leaves) {
                // Only the first event to move a field records it: a second
                // would record the first one's value as the operator's.
                const std::string at = leaf.to_string();
                if (overrides.count(at)) continue;
                overrides[at] = bus->contains(leaf) ? std::optional<json>{bus->at(leaf)}
                                                    : std::nullopt;
                recorded.push_back(at);
            }
            if (overrides.empty()) event_bus_overrides_.erase(id);
        }
    }
    const PatchBusResult r = apply_bus_patch(id, patch, nullptr);
    if (r != PatchBusResult::Ok && !recorded.empty()) {
        // Refused, so nothing moved: nothing to keep from the save.
        std::lock_guard lock{mutex_};
        if (auto it = event_bus_overrides_.find(id); it != event_bus_overrides_.end()) {
            for (const auto& at : recorded) it->second.erase(at);
            if (it->second.empty()) event_bus_overrides_.erase(it);
        }
    }
    return r;
}

ProjectState::PatchBusResult ProjectState::apply_bus_patch(const std::string& id,
                                                           const json& patch,
                                                           std::string* materialised_output) {
    if (materialised_output) materialised_output->clear();
    std::string to_materialise;
    std::string materialise_device;   // the real, present name it refers to
    // The whole patch is parsed and checked BEFORE anything is mutated, so a
    // refused patch leaves the bus exactly as it was rather than half-applied
    // — and so a rejected edge is never stored, never persisted, and never
    // reaches the engine. Every bus→bus rule (D6/D25) lives in
    // validate_bus_output_locked; the role rules (D24) are here.
    bool          output_patched = false;
    bool          output_legacy  = false;
    BusOutputKind new_kind       = BusOutputKind::Bus;
    std::string   new_target;
    if (patch.contains("output") && patch["output"].is_object()) {
        const auto out = parse_output_spec(patch["output"]);
        output_patched = true;
        output_legacy  = out.legacy_master;
        new_kind       = out.kind;
        new_target     = out.target;
    }
    // Roles: {master:true} / {preview:true} move the role here; false is a
    // request to drop it, which has no meaning — a project always has one of
    // each — so it is refused rather than ignored.
    bool take_master  = false;
    bool take_preview = false;
    if (patch.contains("master")) {
        if (!patch["master"].is_boolean() || !patch["master"].get<bool>())
            return PatchBusResult::RoleCannotBeDropped;
        take_master = true;
    }
    if (patch.contains("preview")) {
        if (!patch["preview"].is_boolean() || !patch["preview"].get<bool>())
            return PatchBusResult::RoleCannotBeDropped;
        take_preview = true;
    }
    if (take_master && take_preview) return PatchBusResult::RoleConflict;

    // Aux sends (M1). The whole list, not a delta: a send has no identity the
    // caller could address apart from its destination, and "here is what this
    // bus sends to now" is both what the UI has and what leaves no room for a
    // partial apply. Parsed here, validated under the lock below, and only
    // then stored — the same order the output edge follows, so a refused send
    // leaves the bus exactly as it was.
    bool                     sends_patched = false;
    std::vector<BusDef::Send> new_sends;
    if (patch.contains("sends") && patch["sends"].is_array()) {
        sends_patched = true;
        for (const auto& s : patch["sends"]) {
            if (!s.is_object()) continue;
            BusDef::Send snd;
            snd.id = s.value("id", std::string{});
            if (snd.id.empty()) continue;
            snd.level_db  = std::clamp(s.value("levelDb", 0.0f), -120.0f, 12.0f);
            snd.pre_fader = s.value("tap", std::string{"post"}) == "pre";
            new_sends.push_back(std::move(snd));
        }
    }

    std::string old_master_id, old_preview_id;   // previous holders, when a role moves
    {
        std::lock_guard lock{mutex_};
        const BusDef* self = nullptr;
        for (const auto& b : buses_) if (b.id == id) { self = &b; break; }
        if (!self) return PatchBusResult::NotFound;

        if (output_legacy) {
            new_target = master_bus_id_locked();
            Logger::warn("patch_bus: output.type \"master\" is retired; routing bus '{}' to "
                         "the master bus '{}' instead", id, new_target);
        }
        // What the bus will look like after the patch, for the role checks:
        // a role may arrive in the same request as the output that qualifies
        // it.
        const BusOutputKind kind_after = output_patched ? new_kind : self->output_kind;

        if (take_master && !self->master) {
            if (self->preview)                       return PatchBusResult::RoleConflict;
            if (kind_after != BusOutputKind::Output) return PatchBusResult::RoleNeedsOutput;
            old_master_id = master_bus_id_locked();
        } else {
            take_master = false;   // already the holder: nothing to move
        }
        if (take_preview && !self->preview) {
            if (self->master)                        return PatchBusResult::RoleConflict;
            if (kind_after != BusOutputKind::Output) return PatchBusResult::RoleNeedsOutput;
            // Validate the resulting send list, so clearing sends and moving
            // the role can be one atomic edit.
            if (!(sends_patched ? new_sends : self->sends).empty())
                return PatchBusResult::RefusedPreviewSend;
            // Nothing may feed the preview bus (D25). Refused rather than
            // re-pointed: the feeders are routing the operator chose.
            for (const auto& b : buses_) {
                if (b.id != id && b.output_kind == BusOutputKind::Bus && b.output_target == id)
                    return PatchBusResult::RoleTargetFed;
                if (b.id != id && std::any_of(b.sends.begin(), b.sends.end(),
                        [&](const BusDef::Send& send) { return send.id == id; }))
                    return PatchBusResult::RoleTargetFed;
            }
            old_preview_id = preview_bus_id_locked();
        } else {
            take_preview = false;
        }

        if (output_patched) {
            // Validated as the bus will be once the roles land: the holder
            // of a role is held to that role's rules even in the request
            // that grants it. Cheapest way to say so is to flip the flags
            // on a copy.
            const auto v = [&] {
                if (!take_master && !take_preview)
                    return validate_bus_output_locked(id, new_kind, new_target);
                // The role rules above already required Output-kind, and an
                // Output-kind edge has nothing else to check.
                return new_kind == BusOutputKind::Output ? PatchBusResult::Ok
                                                         : PatchBusResult::RoleNeedsOutput;
            }();
            if (v != PatchBusResult::Ok) {
                Logger::warn("patch_bus: refusing to route bus '{}' to '{}'", id, new_target);
                return v;
            }

            // Picking a device from the strip used to write that device's name
            // straight into the document as the bus's output target, leaning on
            // OutputMap's identity fallback to resolve it. That put a sound-card
            // name back inside the portable show file — the exact leak the
            // logical-output map exists to close.
            //
            // So a target that names a device present on THIS machine, and that
            // the map does not already carry, is materialised as a logical
            // output of that name. The document still says "Scarlett 2i2", but
            // it now says it as a logical output the map really carries, and the
            // operator can see and re-point it in the output map like any other.
            // At another venue the name is simply unmapped, `bound` is false and
            // the strip says so, instead of the mapping being invisible.
            //
            // Stereo on hardware 0/1, matching exactly what the identity
            // fallback produced, so nothing about where the audio goes changes
            // on the machine that made the choice.
            //
            // Built-ins are excluded: they carry their own meaning when unmapped
            // (D26) and writing an entry for them would override it.
            if (output_patched && new_kind == BusOutputKind::Output &&
                !new_target.empty() &&
                new_target != kMainOutputName &&
                new_target != kPreviewOutputName &&
                !outputs_.has(new_target) &&
                device_present_locked(new_target)) {
                to_materialise     = new_target;
                materialise_device = present_device_locked(new_target);
            }
        }

        // Sends, validated against the graph as it stands. The bus's OWN sends
        // — the ones about to be replaced — cannot affect the answer: the
        // question is "can the destination reach this bus", and a walk that
        // reaches this bus has already found the cycle and stopped, so it
        // never follows this bus's out-edges. That is why each candidate can
        // be checked independently and why the old list being still in place
        // does not skew it.
        if (sends_patched) {
            std::vector<BusDef::Send> accepted;
            accepted.reserve(new_sends.size());
            for (const auto& snd : new_sends) {
                // Two entries for one destination is a malformed request whose
                // intent is unambiguous, and the engine keys sends by
                // destination anyway. Keep the first rather than refuse.
                if (std::any_of(accepted.begin(), accepted.end(),
                                [&](const BusDef::Send& a) { return a.id == snd.id; }))
                    continue;
                const auto v = validate_bus_send_locked(id, snd.id);
                if (v != PatchBusResult::Ok) {
                    Logger::warn("patch_bus: refusing a send from bus '{}' to '{}'",
                                 id, snd.id);
                    return v;
                }
                accepted.push_back(snd);
            }
            new_sends = std::move(accepted);
        }
    }

    // Outside the lock: save() is file I/O, and OutputMap takes its own.
    if (!to_materialise.empty()) {
        outputs_.set(to_materialise,
                     {OutputMap::Channel{materialise_device, 0},
                      OutputMap::Channel{materialise_device, 1}});
        if (outputs_.save()) {
            Logger::info("patch_bus: '{}' named device '{}'; added it to the output map "
                         "so the project references a logical output rather than a device",
                         id, to_materialise);
            if (materialised_output) *materialised_output = to_materialise;
        } else {
            // The routing still works through the identity fallback; only the
            // explicit entry is missing, so this is a warning, not a failure.
            Logger::warn("patch_bus: could not save the output map after adding '{}'",
                         to_materialise);
        }
    }

    BusDef     updated;
    BusRouting routing;
    bool       found        = false;
    bool       needs_rewire = false;
    bool       width_moved  = false;
    bool       pan_moved    = false;
    bool       dsp_moved    = false;
    bool       order_moved  = false;
    bool       sends_moved  = false;
    {
        std::lock_guard lock{mutex_};
        for (auto& b : buses_) {
            if (b.id != id) continue;
            found = true;
            if (patch.contains("name"))   b.display_name = patch.value("name", b.display_name);
            if (patch.contains("color"))  b.color        = patch.value("color", b.color);
            if (patch.contains("order")) {
                b.order     = patch.value("order", b.order);
                order_moved = true;
            }
            if (patch.contains("gainDb")) b.gain_db      = patch.value("gainDb", b.gain_db);
            if (patch.contains("mute"))   b.muted        = patch.value("mute", b.muted);
            if (patch.contains("width")) {
                const int w = std::clamp(patch.value("width", b.width), 1, 2);
                if (w != b.width) { b.width = w; needs_rewire = true; width_moved = true; }
            }
            if (patch.contains("pan")) {
                const float p = std::clamp(patch.value("pan", b.pan), -1.0f, 1.0f);
                if (p != b.pan) { b.pan = p; pan_moved = true; }
            }
            if (patch.contains("dsp")) {
                merge_bus_dsp(patch["dsp"], b.dsp);
                dsp_moved = true;
            }
            if (output_patched &&
                (new_kind != b.output_kind || new_target != b.output_target)) {
                b.output_kind   = new_kind;
                b.output_target = new_target;
                needs_rewire    = true;
            }
            if (sends_patched) {
                b.sends = std::move(new_sends);
                // Not `needs_rewire`: that tears the output edge down and
                // builds it again, and nothing about the output changed.
                // wire_bus_sends reconciles instead, re-issuing what is still
                // wanted in place so a level change does not gap the send it
                // is changing.
                sends_moved = true;
            }
            // The role lands here, atomically with the previous holder losing
            // it: one write, one broadcast (D24).
            if (take_master)  b.master  = true;
            if (take_preview) b.preview = true;
            updated = b;
            break;
        }
        if (!found) return PatchBusResult::NotFound;
        if (take_master) {
            for (auto& b : buses_) if (b.id != id) b.master = false;
        }
        if (take_preview) {
            for (auto& b : buses_) if (b.id != id) b.preview = false;
        }
        if (order_moved) {
            // A reorder is a drop onto the rail (D31): the moved bus takes the
            // requested order — winning a tie against the bus already there,
            // so "put me where X is" lands before X — and the rail is then
            // renumbered 1..N so orders stay dense and the next drop has an
            // unambiguous answer. The role holders are pinned and keep their
            // own sort keys.
            std::stable_sort(buses_.begin(), buses_.end(),
                             [&](const BusDef& a, const BusDef& b) {
                                 if (a.order != b.order) return a.order < b.order;
                                 return a.id == id && b.id != id;
                             });
            int next = 1;
            for (auto& b : buses_) {
                if (b.master || b.preview) continue;
                b.order = next++;
                if (b.id == id) updated.order = b.order;
            }
        }
        std::stable_sort(buses_.begin(), buses_.end(),
                         [](const BusDef& a, const BusDef& b) { return a.order < b.order; });
        write_buses_to_document_locked();
        auto it = bus_routings_.find(id);
        if (it != bus_routings_.end()) routing = it->second;
    }

    // Level and mute apply straight to the live strip — no rewire, no gap.
    if (!routing.mixer.empty()) {
        if (auto* m = engine_.find_mixer_channel(routing.mixer)) {
            m->set_gain_db(updated.gain_db);
            m->set_mute(updated.muted);
            if (patch.contains("name")) m->set_display_name(updated.display_name);
        }
        if (take_master || take_preview) {
            // Both holders change hands: the old one comes off its role pair
            // and goes back on the desk as an ordinary bus, the new one
            // leaves its pool pair for the role's. Width is re-sent too, as
            // the plain rewire path below does — a role move that also
            // changed width must not lose it.
            if (width_moved) {
                engine_.set_mixer_width(routing.mixer,
                                        static_cast<audio::ChannelCount>(updated.width));
            }
            if (take_master)  rewire_role_move(true,  old_master_id,  id);
            if (take_preview) rewire_role_move(false, old_preview_id, id);
            if (take_master) {
                // The house pair now belongs to this bus, and the resolver
                // already says every cue without a busId lands here — but a
                // cue that is PLAYING is still routed to the old holder's
                // strip, which just left the house pair for a pool one. So
                // the house went quiet while the mixer showed the cue on the
                // new master. Re-route every loaded cue that now resolves
                // here, exactly as update_item does for a busId change.
                std::vector<std::string> inherited;
                {
                    std::lock_guard lock{mutex_};
                    for (const auto& [uuid, cue] : item_uuid_to_cue_) {
                        (void)cue;
                        if (resolve_item_bus(uuid) == id) inherited.push_back(uuid);
                    }
                }
                if (!inherited.empty()) {
                    reroute_items_to_buses(inherited);
                    Logger::info("patch_bus: master role moved to '{}' — re-routed {} cue(s) live",
                                 id, inherited.size());
                }
            }
        } else if (needs_rewire) {
            // Width is part of needs_rewire, and it also decides how PFL
            // places this strip in the monitor — so the engine has to be told
            // even for a bus that is only ever listened to.
            engine_.set_mixer_width(routing.mixer,
                                    static_cast<audio::ChannelCount>(updated.width));
            if (updated.output_kind == BusOutputKind::Output) refresh_device_cache();
            unwire_bus(routing);
            wire_bus(updated, routing);
            std::lock_guard lock{mutex_};
            bus_routings_[id] = routing;
        } else if (pan_moved) {
            // Send gains only — a pan drag must not tear the routing down.
            apply_bus_pan(updated, routing);
        }
        // Aux sends (M1). Reconciled rather than rewired, and on three
        // triggers: the send list itself changed, or pan or width moved —
        // both of which are half of the lane law a send rides on, exactly as
        // they are for the output edge. Skipped where a branch above already
        // went through wire_bus (needs_rewire) or rewire_role_move (a role
        // change), since both reconcile the sends themselves.
        if ((sends_moved || pan_moved || width_moved) &&
            !needs_rewire && !take_master && !take_preview) {
            wire_bus_sends(updated, routing);
            std::lock_guard lock{mutex_};
            bus_routings_[id] = routing;
        }
        // Tone controls never touch routing: new coefficients into the strip's
        // own slot and nothing else moves. After a role move the strip may
        // have just become the preview bus, whose mono-check rides on these.
        if (dsp_moved || take_preview) {
            engine_.set_mixer_dsp(routing.mixer, dsp_params_for(updated));
        }
    }

    // A bus's width is half of the lane law on every send that FEEDS it (D8):
    // a stereo submix arriving at a bus that has just become mono has to fold
    // at -3 dB rather than lose its right-hand lane. Done outside the block
    // above because it is about other buses' strips, not this one's.
    if (width_moved) rewire_bus_feeders(id);
    return PatchBusResult::Ok;
}

void ProjectState::rewire_role_move(bool master_role, const std::string& old_id,
                                    const std::string& new_id) {
    // Everything below runs with mutex_ released — wire_bus opens devices and
    // every engine call takes its own lock — so the definitions are copied
    // out first. buses_ already carries the flags as they now are.
    BusDef     old_def, new_def;
    BusRouting old_routing, new_routing;
    bool       have_old = false, have_new = false;
    {
        std::lock_guard lock{mutex_};
        for (const auto& b : buses_) {
            if (b.id == old_id) { old_def = b; have_old = true; }
            if (b.id == new_id) { new_def = b; have_new = true; }
        }
        if (auto it = bus_routings_.find(old_id); it != bus_routings_.end()) old_routing = it->second;
        if (auto it = bus_routings_.find(new_id); it != bus_routings_.end()) new_routing = it->second;
    }
    if (!have_new || new_routing.mixer.empty()) return;

    if (!master_role) {
        // Whatever was being auditioned was routed into the OLD preview
        // strip, which is about to become an ordinary bus — possibly one that
        // reaches the house. Stopped, not moved: an audition is momentary
        // and the operator can start it again on the new bus.
        stop_preview();
        // The new holder is the destination now, not a source. The engine's
        // tap loop skips it anyway; the flag is cleared so the surface agrees.
        engine_.set_mixer_pfl(new_routing.mixer, false);
    }
    refresh_device_cache();

    // Old holder first: the role's pair comes free before the new holder
    // claims it, so the two are never both on it. The old bus then goes back
    // on the desk exactly as an ordinary Output-kind bus would — a pool pair
    // for its target (which may resolve to nothing; it is valid and silent
    // then, as any bus is).
    if (have_old && !old_routing.mixer.empty()) {
        if (!master_role) engine_.set_monitor_mixer({});
        unwire_bus(old_routing);
        wire_bus(old_def, old_routing);
        std::lock_guard lock{mutex_};
        bus_routings_[old_id] = old_routing;
    }
    unwire_bus(new_routing);
    wire_bus(new_def, new_routing);
    {
        std::lock_guard lock{mutex_};
        bus_routings_[new_id] = new_routing;
    }
    // Nominated after wiring, as materialise_buses does, so the engine never
    // sees a monitor that is not connected to anything.
    if (master_role) engine_.set_master_mixer(new_routing.mixer);
    else             engine_.set_monitor_mixer(new_routing.mixer);

    // The old holder's DSP is rebuilt too: if it was the preview bus with
    // mono-check on, its width was being forced to 0, and that belongs to
    // the role, not the bus.
    if (have_old && !old_routing.mixer.empty()) {
        engine_.set_mixer_dsp(old_routing.mixer, dsp_params_for(old_def));
    }
    Logger::info("{} role moved: '{}' -> '{}'",
                 master_role ? "master" : "preview",
                 have_old ? old_def.display_name : std::string{"(none)"},
                 new_def.display_name);
}

void ProjectState::rewire_bus_feeders(const std::string& target_id) {
    std::vector<std::pair<BusDef, BusRouting>> feeders;
    std::vector<std::pair<BusDef, BusRouting>> senders;
    {
        std::lock_guard lock{mutex_};
        for (const auto& b : buses_) {
            const auto rit = bus_routings_.find(b.id);
            if (rit == bus_routings_.end() || rit->second.mixer.empty()) continue;
            if (b.output_kind == BusOutputKind::Bus && b.output_target == target_id)
                feeders.emplace_back(b, rit->second);
            // A SEND into this bus rides the same width-aware law (D8), so a
            // bus that has just become mono has to fold everything arriving on
            // a send as well as everything arriving on an output. Collected
            // separately because the two are re-issued by different calls.
            if (std::any_of(b.sends.begin(), b.sends.end(),
                            [&](const BusDef::Send& s) { return s.id == target_id; }))
                senders.emplace_back(b, rit->second);
        }
    }
    // route_mixer_to_mixer replaces the send in place, so the edge never goes
    // away and nothing recorded in the routing changes — there is nothing to
    // write back.
    for (const auto& [def, routing] : feeders) apply_bus_pan(def, routing);
    // Same property for route_mixer_send, so the copy of the routing these
    // take is written back nowhere either: every send in the list is re-issued
    // and none is removed, so wired_sends comes out identical.
    for (auto& [def, routing] : senders) wire_bus_sends(def, routing);
}

bool ProjectState::set_bus_pfl(const std::string& id, bool on) {
    audio::MixerChannelId mixer;
    {
        std::lock_guard lock{mutex_};
        const auto bit = std::find_if(buses_.begin(), buses_.end(),
                                      [&](const BusDef& b) { return b.id == id; });
        if (bit == buses_.end()) return false;
        // The preview bus is the destination, not a source. The engine
        // refuses this too; catching it here means the API can say so.
        if (bit->preview) return false;
        mixer = mixer_for_bus(id);
    }
    if (mixer.empty()) return false;
    engine_.set_mixer_pfl(mixer, on);
    return true;
}

std::size_t ProjectState::clear_all_pfl() {
    return engine_.clear_all_pfl();
}

bool ProjectState::delete_bus(const std::string& id, std::string* why) {
    if (why) why->clear();
    BusRouting routing;
    // Buses whose output fed the one going away, and what they are now.
    std::vector<std::pair<BusDef, BusRouting>> retargeted;
    {
        std::lock_guard lock{mutex_};
        auto it = std::find_if(buses_.begin(), buses_.end(),
                               [&](const BusDef& b) { return b.id == id; });
        if (it == buses_.end()) { if (why) *why = "not found"; return false; }
        if (it->master || it->preview) {
            // A role is moved, never deleted with its bus (D24).
            const char* role = it->master ? "Master" : "Preview";
            Logger::warn("delete_bus: '{}' holds the {} role and cannot be deleted", id, role);
            if (why) *why = std::string{"this bus holds the "} + role + " role; move it first";
            return false;
        }
        buses_.erase(it);

        // D9: a bus that fed the deleted one goes to the master bus rather
        // than being silently orphaned. Losing a submix is a routing change
        // the operator can see and undo; a strip that quietly stops reaching
        // an output is one they find out about from the room.
        const std::string master_id = master_bus_id_locked();
        std::unordered_set<std::string> touched;
        for (auto& b : buses_) {
            if (b.output_kind != BusOutputKind::Bus || b.output_target != id) continue;
            b.output_kind   = BusOutputKind::Bus;
            b.output_target = master_id;
            touched.insert(b.id);
            Logger::info("delete_bus: bus '{}' fed '{}'; re-routed to the master bus",
                         b.display_name, id);
        }

        // A SEND to the deleted bus is DROPPED, not retargeted, which is the
        // opposite of what D9 does for an output above — and deliberately.
        // An output is the whole signal and must land somewhere or the bus
        // goes silent, so the master bus is the safe answer. A send is an
        // extra copy at a chosen level for a chosen purpose: a foldback, a
        // record feed. Moving one to the master bus would put a monitor mix
        // into the house, which is the accident, not the recovery.
        for (auto& b : buses_) {
            const auto before = b.sends.size();
            b.sends.erase(std::remove_if(b.sends.begin(), b.sends.end(),
                                         [&](const BusDef::Send& s) { return s.id == id; }),
                          b.sends.end());
            if (b.sends.size() == before) continue;
            touched.insert(b.id);
            Logger::info("delete_bus: dropped bus '{}'s send to '{}'", b.display_name, id);
        }

        // Copied only now that both edits have landed. Taking the definition
        // during either loop above would capture a bus mid-edit — one that had
        // its output moved but still listed the send that is about to go, and
        // would then be re-wired from that stale copy.
        for (const auto& b : buses_) {
            if (!touched.count(b.id)) continue;
            const auto rit = bus_routings_.find(b.id);
            retargeted.emplace_back(b, rit == bus_routings_.end() ? BusRouting{} : rit->second);
        }

        // Items pointing at the bus that just went away fall back to the
        // master bus by losing their assignment, rather than being left
        // dangling.
        for_each_item(document_, [&](json& item, const std::string&) {
            if (item.contains("busId") && item["busId"].is_string() &&
                item["busId"].get<std::string>() == id) {
                item.erase("busId");
            }
        });
        write_buses_to_document_locked();

        auto rit = bus_routings_.find(id);
        if (rit != bus_routings_.end()) {
            routing = rit->second;
            bus_routings_.erase(rit);
        }
    }

    if (!routing.mixer.empty()) {
        unwire_bus(routing);                       // returns the pair to the pool
        // Removing the strip also drops every edge either way, so a feeder's
        // send goes with it — but the feeder's own record of that send does
        // not, which is what unwire_bus below clears before it is re-wired.
        engine_.remove_mixer_channel(routing.mixer);
    }

    // The feeders, now on the master bus, are wired to it for real. Done
    // after the deleted strip is gone so nothing is briefly routed to both.
    for (auto& [def, r] : retargeted) {
        if (r.mixer.empty()) continue;
        unwire_bus(r);
        wire_bus(def, r);
        std::lock_guard lock{mutex_};
        bus_routings_[def.id] = r;
    }
    Logger::info("delete_bus: '{}'", id);
    return true;
}

std::string ProjectState::resolve_item_bus(const std::string& item_uuid) const {
    if (item_uuid.empty()) return master_bus_id_locked();

    // Walk the tree carrying the nearest ancestor's assignment down. An item's
    // own busId overrides whatever it inherited, so "item beats group" falls
    // out of the ordering rather than needing a second pass.
    std::string found;
    bool        hit = false;
    std::function<bool(const json&, const std::string&)> walk =
        [&](const json& arr, const std::string& inherited) -> bool {
            if (!arr.is_array()) return false;
            for (const auto& it : arr) {
                if (!it.is_object()) continue;
                std::string effective = inherited;
                if (it.contains("busId") && it["busId"].is_string()) {
                    auto v = it["busId"].get<std::string>();
                    if (!v.empty()) effective = std::move(v);
                }
                if (it.value("uuid", std::string{}) == item_uuid) {
                    found = effective;
                    hit   = true;
                    return true;
                }
                if (it.value("type", std::string{}) == "group" &&
                    it.contains("children") && it["children"].is_array()) {
                    if (walk(it["children"], effective)) return true;
                }
            }
            return false;
        };

    if (document_.contains("items")) walk(document_["items"], std::string{});
    if (!hit && document_.contains("cartOnlyItems") && document_["cartOnlyItems"].is_array()) {
        for (const auto& it : document_["cartOnlyItems"]) {
            if (!it.is_object()) continue;
            if (it.value("uuid", std::string{}) != item_uuid) continue;
            if (it.contains("busId") && it["busId"].is_string())
                found = it["busId"].get<std::string>();
            break;
        }
    }

    if (found.empty()) return master_bus_id_locked();
    // An assignment naming a bus that no longer exists falls back to the
    // master bus rather than leaving the cue unrouted and silent.
    for (const auto& b : buses_) {
        if (b.id == found) return found;
    }
    // Once per unknown bus id, not once per item per resolve. This runs for
    // every item on every save and every mixer poll, so a project carrying a
    // few stale assignments produced a steady stream of identical warnings —
    // the kind of noise that hides the one line that matters mid-show. The set
    // is cleared whenever the bus list is reloaded, so a genuine change says
    // so again.
    if (warned_unknown_buses_.insert(found).second) {
        Logger::warn("resolve_item_bus: item '{}' names unknown bus '{}'; using the master bus. "
                     "The assignment is kept, so it takes effect again if that bus returns.",
                     item_uuid, found);
    }
    return master_bus_id_locked();
}

std::vector<ProjectState::BusInfo> ProjectState::list_buses() const {
    std::vector<BusInfo> out;
    {
    std::lock_guard lock{mutex_};
    out.reserve(buses_.size());
    for (const auto& b : buses_) {
        BusInfo info;
        info.def   = b;
        info.mixer = mixer_for_bus(b.id);
        // Master-kind buses need no binding — they land in the house pair,
        // which the engine always wires. Everything else is bound only if it
        // resolved to real channels when it was wired.
        //
        // Derived on every read, never cached: a Bus-kind bus is bound
        // through whatever its chain ends at (D10), so an output-map edit or
        // a re-route several buses downstream changes this answer with
        // nothing here to update.
        info.bound = bus_reaches_hardware_locked(b.id);
        if (b.output_kind == BusOutputKind::Output) {
            for (const auto& ch : resolve_output_channels_locked(b.output_target, !b.preview)) {
                if (std::find(info.output_devices.begin(), info.output_devices.end(),
                              ch.device) == info.output_devices.end())
                    info.output_devices.push_back(ch.device);
            }
        }
        // Only the preview bus can be folded to mono for auditioning, so only
        // it ever reports it.
        info.mono_check = b.preview && monitor_mono_.load(std::memory_order_relaxed);
        // The master pair its hardware output occupies (D32): the house pair,
        // the reserved pair, or a pool pair — whichever it was wired onto.
        if (const auto rit = bus_routings_.find(b.id); rit != bus_routings_.end()) {
            const auto& r = rit->second;
            if (r.has_masters || r.house_pair || r.reserved_pair)
                info.masters = std::make_pair(r.master_l, r.master_r);
        }
        out.push_back(std::move(info));
    }

    // Attribute every audio item to the bus it actually resolves to, so the
    // caller sees inherited and overridden assignments rather than only the
    // ones written on the item itself.
    const auto attribute = [&](const json& it) {
        if (!it.is_object()) return;
        if (it.value("type", std::string{}) != "audio") return;
        const auto uuid = it.value("uuid", std::string{});
        if (uuid.empty()) return;
        const auto bus_id = resolve_item_bus(uuid);
        for (auto& info : out) {
            if (info.def.id == bus_id) { info.item_uuids.push_back(uuid); return; }
        }
    };
    std::function<void(const json&)> walk = [&](const json& arr) {
        if (!arr.is_array()) return;
        for (const auto& it : arr) {
            attribute(it);
            if (it.is_object() && it.value("type", std::string{}) == "group" &&
                it.contains("children")) {
                walk(it["children"]);
            }
        }
    };
    if (document_.contains("items")) walk(document_["items"]);
    if (document_.contains("cartOnlyItems")) walk(document_["cartOnlyItems"]);
    }

    // PFL is read from the live strip, not the document — it is monitoring
    // state, not part of the show. A project that reopened with PFL latched on
    // some bus would put signal in the operator's headphones for reasons
    // nothing on screen explains. Asked outside the lock: this calls into the
    // engine, which takes its own.
    for (auto& info : out) {
        if (info.mixer.empty()) continue;
        if (auto* m = engine_.find_mixer_channel(info.mixer)) info.pfl = m->is_pfl();
    }
    return out;
}

audio::MixerChannelId ProjectState::mixer_for_bus(const std::string& bus_id) const {
    auto it = bus_routings_.find(bus_id);
    return it == bus_routings_.end() ? audio::MixerChannelId{} : it->second.mixer;
}

bool ProjectState::start_preview(const std::string& item_uuid,
                                 std::optional<double> start_seconds) {
    if (item_uuid.empty()) return false;

    // 1. Resolve the source file and the strip to audition it on, under the
    //    lock. Pre-listen goes to the preview bus — the same strip PFL feeds
    //    — so there is no preview device or preview mixer to set up here any
    //    more. The preview bus is wired when the project is materialised.
    std::filesystem::path file_path;
    double in_point  = 0.0;
    double out_point = 0.0;
    float  gain_db   = 0.0f;
    json   item_snapshot;   // for the volume automation, applied once loaded
    audio::MixerChannelId preview_mixer;
    // What the item names; the file is found once the lock is released, as
    // finding it stats the filesystem (#21).
    json media_ref;
    std::string folder;
    {
        std::lock_guard lock{mutex_};
        folder = json_get_or(document_, "folderPath", std::string{});
        for_each_item(document_,
            [&](json& it, const std::string&) {
                if (it.value("uuid", std::string{}) != item_uuid) return;
                media_ref = json{{"mediaPath", json_get_or(it, "mediaPath", std::string{})},
                                 {"mediaServerPath", json_get_or(it, "mediaServerPath", std::string{})}};
                in_point  = it.value("inPoint", 0.0);
                out_point = it.value("outPoint", 0.0);
                if (it.contains("volumeAutomation"))
                    item_snapshot["volumeAutomation"] = it["volumeAutomation"];
                // The item's own level, same 0..2 linear field playback uses.
                // Auditioning is meant to answer "what will this sound like
                // when I fire it", and a preview that ignored the trim you
                // just set answered a different question — audibly so now
                // that pre-listen and PFL share one meter.
                if (it.contains("volume") && it["volume"].is_number()) {
                    const float lin = it["volume"].get<float>();
                    gain_db = (lin <= 0.0001f) ? -120.0f
                                               : 20.0f * std::log10(lin);
                }
            });
        preview_mixer = mixer_for_bus(preview_bus_id_locked());
    }
    if (media_ref.is_object()) file_path = resolve_media_path(media_ref, folder);
    if (file_path.empty()) {
        Logger::warn("preview: item '{}' has no resolvable file path", item_uuid);
        return false;
    }
    if (preview_mixer.empty()) {
        Logger::warn("preview: the preview bus has no engine strip, so there is "
                     "nowhere to audition '{}'", item_uuid);
        return false;
    }

    // 2. Tear down any in-flight preview cleanly. Keep the mixer + device
    // open if we have them — they're reused below.
    {
        audio::CueId prev_cue;
        {
            std::lock_guard lock{mutex_};
            prev_cue = preview_cue_;
            preview_cue_ = audio::CueId{};
            preview_item_uuid_.clear();
        }
        if (!prev_cue.empty()) {
            engine_.stop(prev_cue);
            engine_.unload_cue(prev_cue);
        }
    }

    // 3. Load the file as a fresh engine cue, route it to the preview strip
    // ONLY (no auto-routing to the house). prime + play.
    const auto cue_id = engine_.load_cue_no_route(file_path);
    if (cue_id.empty()) return false;

    auto* pi = engine_.find_cue(cue_id);
    if (pi) {
        // The item's level, and only that. Not its fades — a preview that
        // faded in would hide the start of what you are checking — and not its
        // LTC, which belongs to the show, not to an audition.
        pi->set_gain_db(gain_db);
        if (pi->source_channel_count() >= 2) {
            // Stereo: L → lane 0, R → lane 1.
            engine_.route_item_source_to_mixer(cue_id, 0, preview_mixer, 0.0f, 0);
            engine_.route_item_source_to_mixer(cue_id, 1, preview_mixer, 0.0f, 1);
        } else {
            // Mono: fan across both lanes.
            engine_.route_item_source_to_mixer(cue_id, 0, preview_mixer, 0.0f,
                                               audio::kAllMixerLanes);
        }
        // The trim, too: the preview card counts down to the out-point, and an
        // audition that ran on past it played audio the show never will.
        pi->set_out_point_seconds(out_point);
        // The automation, though: it is part of "what this will sound like".
        apply_item_envelope(*pi, item_snapshot);
        // "Preview from cursor" starts where the operator put the cursor,
        // anywhere in the file (an out-point before it is ignored: the
        // audition plays to the end of the file instead of stopping at once).
        double from = in_point;
        if (start_seconds) {
            from = std::max(0.0, *start_seconds);
            if (out_point > 0.0 && from >= out_point) pi->set_out_point_seconds(0.0);
        }
        pi->prime(audio::kPrimeSeconds, from);
    }
    engine_.play(cue_id);

    {
        std::lock_guard lock{mutex_};
        preview_cue_       = cue_id;
        preview_item_uuid_ = item_uuid;
    }
    Logger::info("preview: started for item '{}' on the preview bus", item_uuid);
    return true;
}

bool ProjectState::stop_preview() {
    return stop_preview_if(audio::CueId{});
}

bool ProjectState::stop_preview_if(const audio::CueId& expected,
                                   std::optional<std::chrono::milliseconds> fade) {
    const bool faded = fade && fade->count() > 0;
    audio::CueId cue;
    std::function<void()> cb;
    {
        std::lock_guard lock{mutex_};
        if (preview_cue_.empty()) return false;
        if (!expected.empty() && preview_cue_ != expected) return false;
        cue = preview_cue_;
        preview_cue_ = audio::CueId{};
        preview_item_uuid_.clear();
        // A faded audition keeps its decoder until it is silent.
        if (faded) retired_preview_cues_.push_back(cue);
        cb = preview_stopped_broadcaster_;
    }
    if (faded) {
        engine_.stop(cue, *fade);
    } else {
        engine_.stop(cue, std::chrono::milliseconds{0});
        engine_.unload_cue(cue);
    }
    Logger::info("preview: stopped");
    if (cb) cb();
    return true;
}

void ProjectState::poll_preview() {
    audio::CueId live;
    std::vector<audio::CueId> retired;
    {
        std::lock_guard lock{mutex_};
        live = preview_cue_;
        retired.swap(retired_preview_cues_);
    }
    std::vector<audio::CueId> still_fading;
    for (const auto& id : retired) {
        auto* pi = engine_.find_cue(id);
        if (pi && pi->stats().transport != audio::TransportState::Stopped) {
            still_fading.push_back(id);
            continue;
        }
        if (pi) engine_.unload_cue(id);
    }
    if (!still_fading.empty()) {
        std::lock_guard lock{mutex_};
        retired_preview_cues_.insert(retired_preview_cues_.end(),
                                     still_fading.begin(), still_fading.end());
    }
    // The audition reached its end (or anything else stopped the voice: an
    // engine-wide stop from a custom action, a failed play). Nothing else
    // notices: the preview cue is not sequenced and not in list_cues(), so
    // without this the client kept a frozen preview card forever (#60).
    if (!live.empty()) {
        auto* pi = engine_.find_cue(live);
        if (!pi || pi->stats().transport == audio::TransportState::Stopped)
            stop_preview_if(live);
    }
}

std::string ProjectState::current_preview_item_uuid() const {
    std::lock_guard lock{mutex_};
    return preview_item_uuid_;
}

audio::CueId ProjectState::current_preview_cue_id() const {
    std::lock_guard lock{mutex_};
    return preview_cue_;
}

// ---------------------------------------------------------------------------
// Cart slot bindings
// ---------------------------------------------------------------------------
bool ProjectState::cart_slot_is_shown(int slot) const {
    std::lock_guard lock{mutex_};
    return tabs::slot_is_shown(document_, slot);
}

bool ProjectState::set_cart_slot(int slot, const std::string& item_uuid) {
    if (slot < 0 || slot >= tabs::kCartSlotCount) return false;
    std::lock_guard lock{mutex_};
    if (!document_.contains("cartItems") || !document_["cartItems"].is_array()) {
        document_["cartItems"] = json::array();
    }
    auto& arr = document_["cartItems"];
    // Remove any existing binding for this slot.
    arr.erase(std::remove_if(arr.begin(), arr.end(),
                             [&](const json& c){
                                 return c.value("slot", -1) == slot;
                             }),
              arr.end());
    arr.push_back(json{
        {"slot",     slot},
        {"itemUuid", item_uuid},
        {"index",    json::array({-1, slot})},
    });
    return true;
}

std::string ProjectState::cart_item_at(int page, int cart) const {
    std::optional<int> slot;
    {
        std::lock_guard lock{mutex_};
        slot = tabs::slot_of(document_, page, cart);
    }
    return slot ? cart_slot_item_uuid(*slot) : std::string{};
}

std::string ProjectState::cart_item_at_slot(int slot) const {
    {
        std::lock_guard lock{mutex_};
        if (!tabs::slot_is_shown(document_, slot)) return {};
    }
    return cart_slot_item_uuid(slot);
}

json ProjectState::project_tabs() const {
    std::lock_guard lock{mutex_};
    return json{
        {"playlistTabs", document_.value("playlistTabs", json::array())},
        {"cartPages",    document_.value("cartPages",    json::array())},
        {"limits",       tabs::limits()},
    };
}

json ProjectState::set_project_tabs(const json& patch, std::vector<int>* removed_slots) {
    {
        std::lock_guard lock{mutex_};
        for (const char* key : {"playlistTabs", "cartPages"}) {
            if (patch.contains(key)) document_[key] = patch[key];
        }
        tabs::normalise(document_);
        // A page that is gone takes its carts with it (F-18). Left behind,
        // they waited in the page's block of slot numbers, and the next new
        // page, given that block, showed them again. The desktop deletes them
        // itself; this covers every other client of the route.
        if (document_.contains("cartItems") && document_["cartItems"].is_array()) {
            auto& arr = document_["cartItems"];
            for (auto it = arr.begin(); it != arr.end();) {
                const int slot = it->is_object() ? json_get_or(*it, "slot", -1) : -1;
                if (slot >= 0 && !tabs::slot_in_some_page(document_, slot)) {
                    if (removed_slots) removed_slots->push_back(slot);
                    it = arr.erase(it);
                } else {
                    ++it;
                }
            }
            if (document_.contains("cartPinnedKeys"))
                document_["cartPinnedKeys"] = clean_pinned_keys(document_["cartPinnedKeys"], arr);
        }
    }
    return project_tabs();
}

json ProjectState::cart_keys() const {
    std::lock_guard lock{mutex_};
    return json{{"cartSlotKeys", document_.value("cartSlotKeys", json::object())},
                {"cartPinnedKeys", document_.value("cartPinnedKeys", json::object())}};
}

json ProjectState::set_cart_keys(const json& patch) {
    {
        std::lock_guard lock{mutex_};
        if (patch.contains("cartSlotKeys"))
            document_["cartSlotKeys"] = clean_slot_keys(patch["cartSlotKeys"]);
        if (patch.contains("cartPinnedKeys"))
            document_["cartPinnedKeys"] = clean_pinned_keys(
                patch["cartPinnedKeys"], document_.value("cartItems", json::array()));
    }
    return cart_keys();
}

json ProjectState::drop_pins_without_carts() {
    std::lock_guard lock{mutex_};
    if (!document_.contains("cartPinnedKeys")) return nullptr;
    json clean = clean_pinned_keys(document_["cartPinnedKeys"],
                                   document_.value("cartItems", json::array()));
    if (clean == document_["cartPinnedKeys"]) return nullptr;
    document_["cartPinnedKeys"] = clean;
    return clean;
}

json ProjectState::cart_pages() const {
    std::lock_guard lock{mutex_};
    json& doc = const_cast<json&>(document_);
    std::unordered_map<std::string, std::string> names;
    for_each_item(doc, [&](json& it, const std::string&) {
        names[it.value("uuid", std::string{})] = it.value("displayName", std::string{});
    });
    if (const json* show_tabs = tabs::tab_list(document_)) {
        for (const auto& t : *show_tabs) {
            names[std::string{tabs::kTabTargetPrefix} + t.value("id", std::string{})] =
                t.value("name", std::string{});
        }
    }
    json out = json::array();
    int index = 0;
    for (const auto& page : tabs::pages_or_default(document_)) {
        const int base = page.value("slotBase", 0);
        const int size = page.value("size", tabs::kDefaultCartsPerPage);
        json carts = json::array();
        if (document_.contains("cartItems") && document_["cartItems"].is_array()) {
            for (const auto& c : document_["cartItems"]) {
                if (!c.is_object()) continue;
                const int slot = c.value("slot", -1);
                if (slot < base || slot >= base + size) continue;
                const std::string uuid = c.value("itemUuid", std::string{});
                const auto name = names.find(uuid);
                carts.push_back(json{{"cart", slot - base}, {"address", std::to_string(index) + "," +
                                                                        std::to_string(slot - base)},
                                     {"itemUuid", uuid},
                                     {"name", name != names.end() ? name->second : std::string{}}});
            }
        }
        std::sort(carts.begin(), carts.end(), [](const json& a, const json& b) {
            return a.value("cart", 0) < b.value("cart", 0);
        });
        json entry{{"page", index}, {"id", page.value("id", std::string{})},
                   {"name", page.value("name", std::string{})}, {"size", size}, {"carts", std::move(carts)}};
        if (page.contains("color")) entry["color"] = page["color"];
        out.push_back(std::move(entry));
        ++index;
    }
    return out;
}

bool ProjectState::clear_cart_slot(int slot) {
    std::lock_guard lock{mutex_};
    if (!document_.contains("cartItems") || !document_["cartItems"].is_array()) {
        return false;
    }
    auto& arr = document_["cartItems"];
    const auto before = arr.size();
    arr.erase(std::remove_if(arr.begin(), arr.end(),
                             [&](const json& c){
                                 return c.value("slot", -1) == slot;
                             }),
              arr.end());
    return arr.size() != before;
}

// ---------------------------------------------------------------------------
// The meter DSP gate — see set_user_meter_modes() in the header for why this
// is a union and why that is allowed to cross the R2 line.
// ---------------------------------------------------------------------------
std::pair<bool, bool> ProjectState::meter_gate_for(const json& settings) const {
    const std::string implied = project_meter_mode(settings);
    bool true_peak = implied == audio::kMeterModeTruePeak;
    bool loudness  = implied == audio::kMeterModeLoudness;

    std::lock_guard lock{user_meter_modes_mutex_};
    for (const auto& m : user_meter_modes_) {
        if (m == audio::kMeterModeTruePeak) true_peak = true;
        if (m == audio::kMeterModeLoudness) loudness  = true;
    }
    return {true_peak, loudness};
}

void ProjectState::apply_meter_gate() {
    json settings_snap;
    {
        std::lock_guard lock{mutex_};
        settings_snap = document_.value("settings", json::object());
    }
    const auto [want_true_peak, want_loudness] = meter_gate_for(settings_snap);

    // Same diffing discipline as the mirror: turning metering on or off walks
    // every item and channel, so it happens only when the answer actually
    // moved. An operator opening a second window must not re-arm the DSP.
    std::lock_guard alock{applied_engine_settings_mutex_};
    const auto& prev = applied_engine_settings_;
    if (!prev || prev->true_peak != want_true_peak)
        engine_.set_true_peak_metering(want_true_peak);
    if (!prev || prev->loudness != want_loudness)
        engine_.set_loudness_metering(want_loudness);
    if (applied_engine_settings_) {
        applied_engine_settings_->true_peak = want_true_peak;
        applied_engine_settings_->loudness  = want_loudness;
    }
}

void ProjectState::set_user_meter_modes(std::vector<std::string> modes) {
    {
        std::lock_guard lock{user_meter_modes_mutex_};
        if (modes == user_meter_modes_) return;
        user_meter_modes_ = std::move(modes);
    }
    apply_meter_gate();
}

// ---------------------------------------------------------------------------
// Settings patches
// ---------------------------------------------------------------------------
bool ProjectState::patch_settings(const json&               patch,
                                  std::vector<std::string>* dropped_out,
                                  bool                      from_event) {
    if (!patch.is_object()) return false;
    std::vector<std::string> dropped;
    bool ltc_output_changed      = false;
    bool default_device_changed  = false;
    bool output_target_changed   = false;
    bool limiter_toggle_changed  = false;
    bool limiter_disabled        = false;
    bool ballistics_changed      = false;
    bool meter_gate_changed      = false;
    float new_ceiling_db         = -0.3f;
    audio::MeterBallistics new_ballistics{};
    {
        std::lock_guard lock{mutex_};
        if (!document_.contains("settings") || !document_["settings"].is_object()) {
            document_["settings"] = json::object();
        }
        for (auto& [k, v] : patch.items()) {
            // A pre-2.5 client (or a Companion button written against the old
            // key) still patches ltcDevice. Land it on ltcOutput rather than
            // storing a second copy: a device name IS a usable logical name,
            // and two keys meaning the same thing is exactly the drift R1's
            // one-writer-per-value rule exists to prevent (D38). The load-time
            // migration handles the same field arriving inside a document.
            std::string key = k;
            if (key == "ltcDevice") {
                key = "ltcOutput";
                document_["settings"].erase("ltcDevice");
                Logger::warn("settings patch: 'ltcDevice' is now 'ltcOutput' — "
                             "applied as a logical output name");
            }

            // Validate before anything else: a key that does not survive the
            // registry must not fire its side effect either, or a rejected
            // value would still be heard while never being stored.
            std::string why;
            const auto  accepted = validate_setting(key, v, why);
            if (!accepted) {
                dropped.push_back(k);
                Logger::warn("settings patch: dropped '{}' — {}", k, why);
                continue;
            }

            if (key == "ltcOutput")           ltc_output_changed     = true;
            if (key == "defaultOutputDevice") default_device_changed = true;
            if (key == "outputTarget")        output_target_changed  = true;
            if (key == "disableLimiter") {
                limiter_toggle_changed = true;
                limiter_disabled       = accepted->get<bool>();
            }
            if (key == "meterBallistics" || key == "meterBallisticsCustom") {
                ballistics_changed = true;
            }
            // outputTarget is the only project key left that can move the
            // meter gate: it sets the unit this show implies, and since U4
            // that is all the document says about metering.
            if (key == "outputTarget") meter_gate_changed = true;
            if (from_event) {
                // The first event to move a key records the operator's value;
                // a second would record the first one's.
                if (!event_settings_overrides_.count(key)) {
                    const auto& s = document_["settings"];
                    event_settings_overrides_[key] = s.contains(key)
                        ? std::optional<json>{s[key]} : std::nullopt;
                }
            } else if (!(document_["settings"].contains(key) &&
                         document_["settings"][key] == *accepted)) {
                // The operator changed it, so it is the show's again. (The
                // desktop sends its whole settings object on every edit, so an
                // unchanged value is just the event's value coming back.)
                event_settings_overrides_.erase(key);
            }
            document_["settings"][key] = *accepted;
        }
        // outputTargetLevels is derived, so it is never stored — full_document()
        // injects a fresh copy on every read and the broadcast below is built
        // from that. Erasing here also cleans the stale copy out of any project
        // saved before the registry existed, the first time its settings are
        // touched.
        document_["settings"].erase("outputTargetLevels");
        if (output_target_changed) {
            new_ceiling_db = compute_output_target_levels(document_["settings"])
                                 .value("limiterCeilingDb", -0.3f);
        }
        if (ballistics_changed) {
            new_ballistics = meter_ballistics_from_settings(document_["settings"]);
        }
    }
    // Re-apply routing when output / device selections change mid-playback.
    if (ltc_output_changed)     apply_ltc_output_routing();
    if (default_device_changed) apply_default_device_routing();
    // Apply brickwall limiter ceiling for the chosen output platform.
    if (output_target_changed)  engine_.set_master_ceiling_db(new_ceiling_db);
    // Enable/disable the limiter live so the change is heard immediately.
    if (limiter_toggle_changed) engine_.set_limiter_enabled(!limiter_disabled);
    // Retune every meter live so the operator sees the new feel immediately.
    if (ballistics_changed)     engine_.set_meter_ballistics(new_ballistics);
    // Gate the true-peak / loudness DSP. Delegated rather than computed here:
    // the project is no longer the only voice in that decision, and one owner
    // for the gate is what stops this and a connecting operator from taking
    // turns overwriting each other's answer.
    if (meter_gate_changed) apply_meter_gate();
    // Keep the mirror's applied-settings record in step with what was just
    // applied, so the save that follows this edit sees nothing to re-apply.
    // Re-applying the ceiling is audible (it rebuilds the master limiters),
    // which is why the mirror only applies differences — see the matching
    // block in start_async_mirror().
    {
        std::lock_guard alock{applied_engine_settings_mutex_};
        if (applied_engine_settings_) {
            if (output_target_changed)
                applied_engine_settings_->ceiling_db = new_ceiling_db;
            if (limiter_toggle_changed)
                applied_engine_settings_->limiter_enabled = !limiter_disabled;
            if (ballistics_changed)
                applied_engine_settings_->ballistics = new_ballistics;
            // The meter gate is not folded in here: apply_meter_gate() above
            // already updated this record itself, because it is reachable
            // from paths this function is not on.
        }
    }
    if (dropped_out) *dropped_out = std::move(dropped);
    return true;
}

bool ProjectState::is_legacy_document(const json& doc) const {
    // Heuristic: v2 always has schema_version >= 2.
    if (doc.contains("schema_version") &&
        doc["schema_version"].is_number() &&
        doc["schema_version"].get<int>() >= 2) {
        return false;
    }
    // Anything else with a `carts` or `playlist` array we treat as 1.x.
    return doc.contains("carts") || doc.contains("playlist") || doc.contains("cues_legacy");
}

json ProjectState::upgrade_legacy_document(const json& legacy) const {
    // Conservative translator: build a v2 doc that mirrors 1.x semantics —
    // each cue routes its source channels straight to the default device's
    // hardware channels 0 and 1 (stereo). Mixer channels are auto-created
    // per-cue so individual fades/gains still apply.
    json out;
    out["schema_version"] = 2;
    out["project_name"]   = legacy.value("name", "Untitled (upgraded)");
    out["media_root"]     = legacy.value("media_root", media_root_.string());
    out["cues"]              = json::array();
    out["mixer_channels"]    = json::array();
    out["item_routes"]       = json::array();
    out["mixer_routes"]      = json::array();
    out["master_assignments"]= json::array();

    auto add_cue = [&](const json& src) {
        json c;
        c["id"]            = src.value("id", "");
        c["display_name"]  = src.value("name", src.value("title", "Cue"));
        c["file_path"]     = src.value("path", src.value("file", ""));
        c["artist"]        = src.value("artist", "");
        c["title"]         = src.value("title", "");
        c["duration_sec"]  = src.value("duration", 0.0);
        c["gain_db"]       = src.value("gain_db", src.value("volume_db", 0.0));
        c["fade_in_ms"]    = src.value("fade_in_ms",  static_cast<long long>(0));
        c["fade_out_ms"]   = src.value("fade_out_ms", static_cast<long long>(0));
        c["ltc_enabled"]        = false;
        c["ltc_fps"]            = 4;
        c["ltc_offset_ns"]      = 0;
        c["ltc_start_timecode"] = "00:00:00:00";
        out["cues"].push_back(std::move(c));
    };
    if (legacy.contains("carts") && legacy["carts"].is_array()) {
        for (auto& cart : legacy["carts"]) add_cue(cart);
    }
    if (legacy.contains("playlist") && legacy["playlist"].is_array()) {
        for (auto& it : legacy["playlist"]) add_cue(it);
    }
    if (legacy.contains("cues_legacy") && legacy["cues_legacy"].is_array()) {
        for (auto& it : legacy["cues_legacy"]) add_cue(it);
    }

    // Default device → stereo master channels 0 and 1. The engine fills in the
    // actual DeviceId on apply_to_engine_locked() because we don't know it
    // until a device is opened.
    json a0{{"master_channel", 0}, {"device", ""}, {"hw_channel", 0}};
    json a1{{"master_channel", 1}, {"device", ""}, {"hw_channel", 1}};
    out["master_assignments"].push_back(a0);
    out["master_assignments"].push_back(a1);
    return out;
}

bool ProjectState::load_from_json(const json& doc_in, bool from_disk) {
    // The .liveplay format the Electron client writes today is camelCase and
    // hierarchical (items → groups → audio items). Detect that flavour and
    // store the full document for the client to read back via /api/project.
    // The engine-facing tables (cues_/mixers_/routes_) get populated by
    // the load thread (start_async_mirror) so audio playback works as before.
    if (is_client_document(doc_in)) {
        // Another show, so nothing the old one set going carries on: not a
        // marker it scheduled, not a fade it started (see reset()). Its running
        // items go first: the sequencer would otherwise see their cues vanish
        // and fire their end events into the show being opened.
        //
        // The new document is prepared first (repair, upgrade, credentials
        // opened): a file that turns out to be unreadable halfway must leave
        // the running show exactly as it was, cues, markers and advances
        // included.
        json doc_repaired = doc_in;
        RepairInfo repair = detect_and_repair(doc_repaired);
        if (repair.repaired) {
            Logger::warn("ProjectState::load_from_json: project repaired ({} issue(s)).",
                         repair.issues.size());
            for (const auto& issue : repair.issues)
                Logger::warn("  - {}", issue);
        }
        // Credentials were sealed for disk with this machine's key, bound to
        // where they go; what was sealed elsewhere, or for another address,
        // stays sealed and asks for a sign-in. A document from a request body
        // was copied out of a file at best: its sealed values are never opened
        // (R2-02), only shown as missing.
        if (from_disk) {
            secrets::ensure_key(/*create=*/false);
            open_secrets(doc_repaired);
        } else {
            neutralise_sealed(doc_repaired);
        }

        forget_sequenced_items();
        if (events_) {
            events_->cancel_all();
            events_->reset_plugins();
        }
        if (remote_levels_) remote_levels_->forget();

        {
            std::lock_guard lock{mutex_};
            event_bus_overrides_.clear();   // the old show's
            // Unload any previously-loaded engine cues so we start clean.
            for (auto& [_, id] : item_uuid_to_cue_) engine_.unload_cue(id);
            item_uuid_to_cue_.clear();
            cues_.clear();
            mixers_.clear();
            item_routes_.clear();
            mixer_routes_.clear();
            master_assignments_.clear();
            // The outgoing project's device overrides are meaningless to the
            // incoming one, and their master pairs are never otherwise
            // reclaimed — see release_device_routings_locked().
            release_device_routings_locked();

            event_settings_overrides_.clear();
            document_ = std::move(doc_repaired);
            connection_auth_.clear();
            refresh_connection_auth_locked();
            // Read the incoming document's buses (settling the roles, synthesising if
            // it predates them) and write them back so the shape is canonical
            // from here on. Strips are created after the lock is released.
            load_buses_locked();
            write_buses_to_document_locked();
            // Ensure required top-level keys exist (migrate older client saves).
            if (!document_.contains("settings") || !document_["settings"].is_object()) {
                // Deliberately no defaultOutputDevice and no ltcDevice:
                // load_buses_locked() above has just migrated those onto the
                // master bus and onto ltcOutput respectively, and erased them.
                // Writing either back would undo the migration.
                document_["settings"] = json{
                    {"ltcOutput",           nullptr},
                };
            }
            if (!document_.contains("cartOnlyItems") ||
                !document_["cartOnlyItems"].is_array()) {
                document_["cartOnlyItems"] = json::array();
            }
            // No default theme injected here either — see load(). A document
            // either carries a legacy theme or it does not, and inventing one
            // makes "did anybody choose this?" unanswerable.
            project_name_ = document_.value("name", std::string{"Untitled"});
            update_media_root_from_folder_locked();
            pending_repair_info_ = std::move(repair);
        }

        // Create the engine strips for this project's buses. Outside the lock:
        // every engine call takes its own.
        materialise_buses();

        // Audio mirroring happens off-thread so the client can render the
        // project immediately. Items not yet loaded into the engine will
        // simply fail play() until ready (rare in practice — by the time the
        // user clicks anything, the first batch is usually done).
        start_async_mirror();
        // Arm the first playable item as "Up Next" so the operator's very first
        // GO fires without a click (#28). Reads the document (available now) and
        // is a no-op if something is already armed / playing. Runs after the
        // async mirror kickoff — cues_ is empty at this instant, so the "nothing
        // on air" guard passes on a fresh open.
        arm_first_item_on_open();
        return true;
    }

    // Otherwise: assume server's snake_case schema (current behaviour).
    json doc = doc_in;
    if (is_legacy_document(doc)) {
        Logger::info("ProjectState: detected legacy 1.x document, upgrading.");
        doc = upgrade_legacy_document(doc);
    }

    // unique_lock, not lock_guard: the bus sequence at the bottom of this
    // branch has to hand the lock back before materialise_buses() runs.
    std::unique_lock lock{mutex_};
    for (auto& [_, id] : item_uuid_to_cue_) engine_.unload_cue(id);
    item_uuid_to_cue_.clear();
    primed_cues_.clear();
    cues_.clear();
    mixers_.clear();
    item_routes_.clear();
    mixer_routes_.clear();
    master_assignments_.clear();
    // Same reason as the client branch above: the outgoing project's device
    // overrides mean nothing here, and their master pairs are never otherwise
    // reclaimed — see release_device_routings_locked().
    release_device_routings_locked();
    document_ = default_empty_document();

    project_name_ = doc.value("project_name", std::string{"Untitled"});
    if (doc.contains("media_root") && doc["media_root"].is_string()) {
        media_root_ = util::utf8_to_path(doc["media_root"].get<std::string>());
    }
    // The project folder always wins: media must live inside it so the project
    // stays portable and we never read media from outside the folder. load()
    // injects the authoritative folderPath (the directory the .liveplay sits
    // in) before calling us, so this overrides any stale stored media_root.
    if (doc.contains("folderPath") && doc["folderPath"].is_string()) {
        const std::string folder = doc["folderPath"].get<std::string>();
        if (!folder.empty()) media_root_ = util::utf8_to_path(folder) / "media";
    }

    if (doc.contains("cues") && doc["cues"].is_array()) {
        for (auto& c : doc["cues"]) {
            CueMeta m;
            m.id = audio::CueId{c.value("id", std::string{})};
            m.display_name     = c.value("display_name", "");
            m.file_path        = util::utf8_to_path(c.value("file_path", std::string{}));
            m.artist           = c.value("artist", "");
            m.title            = c.value("title", "");
            m.duration_seconds = c.value("duration_sec", 0.0);
            m.gain_db          = c.value("gain_db", 0.0f);
            m.fade_in_ms  = std::chrono::milliseconds{c.value("fade_in_ms",  (long long)0)};
            m.fade_out_ms = std::chrono::milliseconds{c.value("fade_out_ms", (long long)0)};
            m.ltc_enabled          = c.value("ltc_enabled",        false);
            m.ltc_frame_rate_index = c.value("ltc_fps",            4);
            m.ltc_offset_ns        = std::chrono::nanoseconds{c.value("ltc_offset_ns", (long long)0)};
            m.ltc_start_timecode   = c.value("ltc_start_timecode", std::string{"00:00:00:00"});
            cues_.emplace(m.id.value, std::move(m));
        }
    }
    if (doc.contains("mixer_channels") && doc["mixer_channels"].is_array()) {
        for (auto& m : doc["mixer_channels"]) {
            MixerChannelMeta mm;
            mm.id           = audio::MixerChannelId{m.value("id", std::string{})};
            mm.display_name = m.value("display_name", "");
            mm.gain_db      = m.value("gain_db", 0.0f);
            mm.muted        = m.value("muted",   false);
            // `soloed` is the pre-PFL spelling. Reading it here and writing
            // `pfl` back is the whole of the migration §5.3 asked for — solo
            // was never reachable from the UI, so a document carrying it is
            // unlikely, and the two meant close enough to the same thing for
            // the value to survive.
            mm.pfl          = m.value("pfl", m.value("soloed", false));
            mixers_.emplace(mm.id.value, std::move(mm));
        }
    }
    if (doc.contains("item_routes") && doc["item_routes"].is_array()) {
        for (auto& r : doc["item_routes"]) {
            item_routes_.push_back(RouteSendV2{
                r.value("source_channel", (audio::ChannelIndex)0),
                audio::MixerChannelId{r.value("destination_mixer", std::string{})},
                r.value("gain_db", 0.0f),
                r.value("lane", audio::kAllMixerLanes),
            });
        }
    }
    if (doc.contains("mixer_routes") && doc["mixer_routes"].is_array()) {
        for (auto& r : doc["mixer_routes"]) {
            mixer_routes_.push_back(MixerToMasterV2{
                audio::MixerChannelId{r.value("mixer", std::string{})},
                r.value("master_channel", (audio::MasterChannelIndex)0),
                r.value("gain_db", 0.0f),
                r.value("lane", audio::kAllMixerLanes),
            });
        }
    }
    if (doc.contains("master_assignments") && doc["master_assignments"].is_array()) {
        for (auto& a : doc["master_assignments"]) {
            master_assignments_.push_back(MasterAssignment{
                a.value("master_channel", (audio::MasterChannelIndex)0),
                audio::DeviceId{a.value("device", std::string{})},
                a.value("hw_channel", (audio::ChannelIndex)0),
            });
        }
    }
    apply_to_engine_locked();

    // Same bus sequence the client branch runs, and for the same reason: a
    // document that predates buses does not name any, so this synthesises master
    // and preview buses and writes them into the document. Without it a 1.x or
    // snake_case project came up with an empty mixer — no master, no preview,
    // nothing for /api/buses to report and nowhere for a cue to resolve to.
    // It runs AFTER the document has been populated, because load_buses_locked
    // reads document_ (and migrates settings.defaultOutputDevice out of it).
    //
    // A 1.x document carries no client `items`, so there is nothing to route
    // per-item here: everything it plays goes out of the master, which is
    // exactly where the master bus lands (D1).
    load_buses_locked();
    write_buses_to_document_locked();
    const std::size_t legacy_cue_count = cues_.size();
    lock.unlock();
    // Strips for those buses. Outside the lock: every engine call takes its own.
    materialise_buses();
    // Said out loud because it is a routing decision made on the operator's
    // behalf: this format carries no bus assignments, so everything in it goes
    // to the master bus (D1). No migration wizard — the mixer shows the result.
    Logger::warn("legacy project loaded: this format carries no bus assignments, "
                 "so all {} cue(s) play through the master bus.", legacy_cue_count);
    return true;
}

bool ProjectState::load(const std::filesystem::path& path) {
    try {
        std::ifstream f{path};
        if (!f) {
            Logger::error("ProjectState::load: cannot open '{}'", util::path_to_utf8(path));
            return false;
        }
        json doc;
        f >> doc;
        // The media/ folder always lives next to the .liveplay file, so the
        // project folder is authoritatively the directory the file sits in.
        // Since 2.5 the saved file carries no folderPath at all and this is the
        // only place it comes from; older files carry one baked in wherever
        // they were last saved, which this overwrites. We rewrite it BEFORE
        // load_from_json() because that call kicks off the async engine mirror,
        // which resolves each item's media against folderPath; injecting the
        // real location first is what lets a moved project — or a legacy v1
        // project whose folderPath still points at its original home — resolve
        // its relative "media/..." paths and actually load/play.
        if (path.has_parent_path() && doc.is_object()) {
            doc["folderPath"] = util::path_to_utf8(path.parent_path());
        }
        const bool ok = load_from_json(doc, /*from_disk=*/true);
        if (ok) {
            // Adopting the path re-anchors folderPath and media_root_ onto the
            // file's real location (see set_project_file_path).
            set_project_file_path(path);
            // Normalise media references to the portable relative form now that
            // folderPath points at the file's real location: drops stale
            // absolute mediaServerPaths so the document served to clients (and
            // written on the next save) stays portable across moves.
            //
            // On a copy, outside the lock: it stats and canonicalises every
            // path, which a dead share makes ~21 s per server (#21). The three
            // fields it rewrites go back by uuid, to items that haven't
            // changed them meanwhile.
            json copy;
            {
                std::lock_guard lock{mutex_};
                copy = document_;
            }
            static constexpr const char* kFields[] = {"mediaPath", "mediaServerPath", "waveformPath"};
            const auto fields_of = [](const json& item) {
                json f = json::object();
                for (const char* k : kFields) if (item.contains(k)) f[k] = item[k];
                return f;
            };
            std::unordered_map<std::string, json> before, after;
            for_each_item(copy, [&](json& it, const std::string&) {
                const std::string u = json_get_or(it, "uuid", std::string{});
                if (!u.empty()) before[u] = fields_of(it);
            });
            relativize_media_paths(copy);
            for_each_item(copy, [&](json& it, const std::string&) {
                const std::string u = json_get_or(it, "uuid", std::string{});
                if (!u.empty()) after[u] = fields_of(it);
            });
            std::lock_guard lock{mutex_};
            for_each_item(document_, [&](json& it, const std::string&) {
                const std::string u = json_get_or(it, "uuid", std::string{});
                const auto b = before.find(u), a = after.find(u);
                if (b == before.end() || a == after.end() || b->second == a->second) return;
                if (fields_of(it) != b->second) return;   // changed meanwhile: theirs
                for (const char* k : kFields) {
                    if (a->second.contains(k)) it[k] = a->second[k];
                    else it.erase(k);
                }
            });
        }
        return ok;
    } catch (const std::exception& ex) {
        Logger::error("ProjectState::load failed: {}", ex.what());
        return false;
    }
}

BusMigrationSummary ProjectState::consume_bus_migration_summary() {
    std::lock_guard lock{mutex_};
    BusMigrationSummary result;
    std::swap(result, pending_bus_migration_);
    return result;
}

RepairInfo ProjectState::consume_repair_info() {
    std::lock_guard lock{mutex_};
    RepairInfo result;
    std::swap(result, pending_repair_info_);
    return result;
}

RepairInfo ProjectState::repair_project() {
    json doc;
    {
        std::lock_guard lock{mutex_};
        doc = document_;
    }
    RepairInfo info = detect_and_repair(doc);
    if (info.repaired) {
        std::lock_guard lock{mutex_};
        document_ = std::move(doc);
        Logger::info("ProjectState::repair_project: {} issue(s) repaired.", info.issues.size());
    }
    return info;
}

namespace {
// A string field, or "" when it is absent or not a string. json::value()
// throws on a type mismatch, and these run on every client's poll.
std::string string_field(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

// The file name an audio item refers to: mediaFileName, else the last
// component of mediaPath / mediaServerPath.
std::string item_media_file_name(const json& item) {
    std::string name = string_field(item, "mediaFileName");
    if (!name.empty()) return name;
    for (const char* key : {"mediaPath", "mediaServerPath"}) {
        const std::string p = string_field(item, key);
        if (!p.empty()) return util::path_to_utf8(util::utf8_to_path(p).filename());
    }
    return {};
}

std::string ascii_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// An audio item's media reference, copied out of the document so its file can
// be checked with mutex_ released.
struct MediaRef {
    std::string uuid, display_name, file_name, media_path, server_path;
};

MediaRef media_ref_of(const json& item) {
    return MediaRef{
        string_field(item, "uuid"),
        string_field(item, "displayName"),
        item_media_file_name(item),
        string_field(item, "mediaPath"),
        string_field(item, "mediaServerPath"),
    };
}

// Items naming the same file in the same project share one check.
std::string media_ref_key(const std::string& folder, const MediaRef& r) {
    return folder + '\n' + r.media_path + '\n' + r.server_path;
}

// Media reference -> its file is missing. This is the slow part: never call
// it with mutex_ held.
std::unordered_map<std::string, bool> check_media_refs(const std::string& folder,
                                                       const std::vector<MediaRef>& refs) {
    std::unordered_map<std::string, bool> missing_by_ref;
    for (const auto& r : refs) {
        auto key = media_ref_key(folder, r);
        if (missing_by_ref.count(key)) continue;
        const json item{{"mediaPath", r.media_path}, {"mediaServerPath", r.server_path}};
        const auto path = resolve_media_path(item, folder);
        std::error_code ec;
        missing_by_ref.emplace(std::move(key),
                               path.empty() || !std::filesystem::exists(path, ec));
    }
    return missing_by_ref;
}

// missing_media()'s entries: the refs a check found missing. A ref the check
// hasn't seen (added or relinked since it started) isn't reported.
json missing_entries(const std::string& folder, const std::vector<MediaRef>& refs,
                     const std::unordered_map<std::string, bool>& missing_by_ref) {
    json out = json::array();
    for (const auto& r : refs) {
        const auto it = missing_by_ref.find(media_ref_key(folder, r));
        if (it == missing_by_ref.end() || !it->second) continue;
        out.push_back(json{
            {"uuid",          r.uuid},
            {"displayName",   r.display_name},
            {"mediaFileName", r.file_name},
            {"mediaPath",     r.media_path},
        });
    }
    return out;
}
} // namespace

json ProjectState::missing_media() const {
    // How long a poll waits for a scan, when it waits at all. Local disks
    // finish well inside it. This runs on a Crow I/O thread, which every
    // connection pinned to it shares (WebSockets and GOs included), so past it
    // the poll answers from the last finished scan.
    constexpr auto kMaxWait = std::chrono::milliseconds(250);

    std::string folder;
    std::vector<MediaRef> refs;
    {
        std::lock_guard lock{mutex_};
        folder = string_field(document_, "folderPath");
        // for_each_item only walks; nothing below writes to the document.
        for_each_item(const_cast<json&>(document_), [&](json& item, const std::string&) {
            if (string_field(item, "type") == "audio") refs.push_back(media_ref_of(item));
        });
    }

    // One scan at a time, so polls can't pile up behind a dead mount. Each poll
    // starts one unless one is running. It waits only when the last scan
    // hasn't seen some reference yet (a new show, media added or relinked);
    // otherwise it answers from that scan and the new one serves the next poll.
    const auto scan = media_scan_;
    std::unique_lock lk{scan->m};
    const std::uint64_t wanted = scan->finished + 1;
    const bool all_seen = std::all_of(refs.begin(), refs.end(), [&](const MediaRef& r) {
        return scan->missing_by_ref.count(media_ref_key(folder, r)) > 0;
    });
    if (!scan->running) {
        try {
            std::thread([scan, folder, refs] {
                std::unordered_map<std::string, bool> found;
                bool ok = true;
                try {
                    found = check_media_refs(folder, refs);
                } catch (const std::exception& e) {
                    ok = false;
                    Logger::warn("missing_media: scan failed: {}", e.what());
                }
                std::lock_guard g{scan->m};
                if (ok) scan->missing_by_ref = std::move(found);
                ++scan->finished;
                scan->running = false;
                scan->cv.notify_all();
            }).detach();
            // The thread can't finish before this: it needs scan->m, held here.
            scan->running = true;
            scan->waited_out = false;
        } catch (const std::system_error& e) {
            Logger::warn("missing_media: could not start a scan: {}", e.what());
        }
    }
    // Once one poll has waited the scan out, it is slow (a dead share) or stuck
    // (an NFS hard mount); making every later poll wait too buys nothing.
    if (scan->running && !all_seen && !scan->waited_out &&
        !scan->cv.wait_for(lk, kMaxWait, [&] { return scan->finished >= wanted; }))
        scan->waited_out = true;
    return missing_entries(folder, refs, scan->missing_by_ref);
}

json ProjectState::locate_missing_media(const std::filesystem::path& folder,
                                        bool recursive) {
    namespace fs = std::filesystem;
    json result{{"relinked", json::array()}, {"missing", json::array()}};

    std::string project_folder;
    std::vector<MediaRef> refs;
    fs::path media_dir;
    {
        std::lock_guard lock{mutex_};
        project_folder = string_field(document_, "folderPath");
        for_each_item(const_cast<json&>(document_), [&](json& item, const std::string&) {
            if (string_field(item, "type") == "audio") refs.push_back(media_ref_of(item));
        });
        media_dir = media_root_;
    }
    // A fresh check on this thread rather than the poll's: a relink should act
    // on what is missing now, and walking a folder is slow anyway.
    json missing = missing_entries(project_folder, refs,
                                   check_media_refs(project_folder, refs));
    if (missing.empty()) return result;

    // Index the folder by lower-cased file name; the shallowest match wins
    // because the iterator visits a directory's files before its subfolders'.
    // Capped so pointing it at a drive root can't stall the request forever.
    std::unordered_map<std::string, fs::path> by_name;
    std::unordered_set<std::string> wanted;
    for (const auto& m : missing)
        wanted.insert(ascii_lower(m.value("mediaFileName", std::string{})));
    constexpr std::size_t kMaxEntries = 200000;
    std::size_t seen = 0;
    const auto consider = [&](const fs::directory_entry& e) {
        std::error_code ec;
        if (!e.is_regular_file(ec)) return;
        const auto key = ascii_lower(util::path_to_utf8(e.path().filename()));
        if (wanted.count(key)) by_name.emplace(key, e.path());
    };
    std::error_code ec;
    const auto opts = fs::directory_options::skip_permission_denied;
    if (recursive) {
        for (fs::recursive_directory_iterator it{folder, opts, ec}, end;
             !ec && it != end && seen < kMaxEntries; it.increment(ec), ++seen)
            consider(*it);
    } else {
        for (fs::directory_iterator it{folder, opts, ec}, end;
             !ec && it != end && seen < kMaxEntries; it.increment(ec), ++seen)
            consider(*it);
    }
    if (seen >= kMaxEntries)
        Logger::warn("locate_missing_media: stopped scanning '{}' after {} entries",
                     util::path_to_utf8(folder), kMaxEntries);

    std::error_code fec;
    const fs::path project_base = project_folder.empty()
        ? fs::path{}
        : fs::weakly_canonical(util::utf8_to_path(project_folder), fec);

    // Relative "a/b.wav" form of `p` when it lies inside the project folder.
    const auto inside_project = [&](const fs::path& p) -> std::optional<std::string> {
        if (project_base.empty()) return std::nullopt;
        std::error_code e1, e2;
        const auto canon = fs::weakly_canonical(p, e1);
        const auto rel   = fs::relative(e1 ? p : canon, project_base, e2);
        if (e2 || rel.empty() || *rel.begin() == fs::path("..")) return std::nullopt;
        std::string s = util::path_to_utf8(rel);
        std::replace(s.begin(), s.end(), '\\', '/');
        return s;
    };

    for (const auto& m : missing) {
        const std::string uuid = m.value("uuid", std::string{});
        const auto hit = by_name.find(ascii_lower(m.value("mediaFileName", std::string{})));
        if (hit == by_name.end()) { result["missing"].push_back(m); continue; }

        try {
            fs::path dest = hit->second;
            auto rel = inside_project(dest);
            if (!rel) {
                // Outside the project: copy it in, never overwriting a
                // different file that already has the name.
                fs::create_directories(media_dir);
                const auto src_name = hit->second.filename();
                dest = media_dir / src_name;
                for (int n = 2; fs::exists(dest) && !fs::equivalent(dest, hit->second); ++n) {
                    dest = media_dir / util::utf8_to_path(
                        util::path_to_utf8(src_name.stem()) + " (" + std::to_string(n) + ")" +
                        util::path_to_utf8(src_name.extension()));
                }
                if (!fs::exists(dest)) fs::copy_file(hit->second, dest);
                rel = inside_project(dest);
            }
            json patch{
                {"mediaFileName",   util::path_to_utf8(dest.filename())},
                {"mediaPath",       rel ? *rel : util::path_to_utf8(dest)},
                {"mediaServerPath", util::path_to_utf8(dest)},
            };
            if (update_item(uuid, patch)) {
                result["relinked"].push_back(json{{"uuid", uuid}, {"patch", patch}});
                Logger::info("locate_missing_media: relinked '{}' -> '{}'",
                             uuid, util::path_to_utf8(dest));
            } else {
                result["missing"].push_back(m);
            }
        } catch (const std::exception& e) {
            Logger::warn("locate_missing_media: '{}' failed: {}", uuid, e.what());
            result["missing"].push_back(m);
        }
    }
    return result;
}

void ProjectState::apply_to_engine_locked() {
    // 1) Load every cue's file into the engine. We accept that this can fail
    //    for missing files; the entry stays in the project for the user to
    //    relocate later.
    for (auto& [_, c] : cues_) {
        const auto id = engine_.load_cue(c.file_path, c.id);
        if (!id.empty()) {
            // Cache the lookup once and null-check it — find_cue can return
            // null (e.g. the load raced with an unload) and the previous code
            // dereferenced it up to six times unchecked. 
            auto* cue = engine_.find_cue(id);
            if (!cue) continue;
            cue->set_gain_db(c.gain_db);
            cue->set_fade_in (c.fade_in_ms);
            cue->set_fade_out(c.fade_out_ms);
            if (c.ltc_enabled) {
                cue->set_ltc_enabled(true);
                cue->set_ltc_frame_rate(fps_index_to_rate(c.ltc_frame_rate_index));
                cue->set_ltc_offset(c.ltc_offset_ns);
            }
        }
    }
    // 2) Create mixer channels and apply their gain.
    for (auto& [_, mm] : mixers_) {
        auto created = engine_.create_mixer_channel(mm.display_name);
        // (Engine assigns a fresh id; we keep ours as the canonical one. For
        //  full round-trip we'd thread the requested id through engine — left
        //  as a follow-up so the document/engine ids stay in sync.)
        mm.id = created;
        if (auto* m = engine_.find_mixer_channel(created)) {
            m->set_gain_db(mm.gain_db);
            m->set_mute (mm.muted);
            m->set_pfl  (mm.pfl);
        }
    }
    // 3) Re-apply routes.
    for (auto& r : item_routes_) {
        engine_.route_item_source_to_mixer(audio::CueId{}, r.source_channel,
                                           r.destination_mixer, r.gain_db,
                                           r.lane);
    }
    for (auto& r : mixer_routes_) {
        engine_.route_mixer_to_master(r.mixer, r.master_channel, r.gain_db,
                                      r.lane);
    }
    for (auto& a : master_assignments_) {
        // If the document didn't specify a device (e.g. upgraded legacy
        // project), the assignment is deferred — the control server can
        // bind it to the default device on first open.
        if (!a.device.empty()) {
            engine_.assign_master_to_device(a.master_channel, a.device, a.hw_channel);
        }
    }
}

// ---------------------------------------------------------------------------
// Sequencer — server-side auto-advance, crossfade, ducking restore
// ---------------------------------------------------------------------------
void ProjectState::start_sequencer() {
    sequencer_running_.store(true, std::memory_order_release);
    sequencer_thread_ = std::thread([this]{ sequencer_loop(); });
}

void ProjectState::stop_sequencer() {
    sequencer_running_.store(false, std::memory_order_release);
    if (sequencer_thread_.joinable()) sequencer_thread_.join();
}

void ProjectState::sequencer_loop() {
    using namespace std::chrono_literals;

    // How often this loop wakes to look at every playing item. Nothing here can
    // notice anything sooner than its next pass, so every "a hair before X"
    // below is measured against it.
    constexpr auto kPollInterval = 50ms;

    // How far before an item's out-point to start the next cue for a seamless
    // (gapless) auto-advance. Must exceed the poll interval plus a little
    // device/ring slack, so the incoming cue is already sounding by the time
    // the outgoing reaches its out-point. The resulting overlap of program
    // tails (~0.1 s) is inaudible and replaces the previous silent gap.
    //
    // Derived from the poll rather than written as 0.10, because that is what
    // it IS: one interval to be sure of seeing the marker, one for slack. As a
    // literal it was a number that silently stopped being enough the moment
    // anyone changed the sleep below — the two are one decision, not two.
    constexpr double kSeamlessLeadSec =
        2.0 * std::chrono::duration<double>(kPollInterval).count();

    // Event markers (#84) due within this much of the playhead are handed to
    // the dispatcher with a delay, so they fire on their mark instead of on
    // the next pass: 1.5 polls, so a marker is always seen one pass early.
    constexpr double kEventLookaheadSec =
        1.5 * std::chrono::duration<double>(kPollInterval).count();
    // A playhead that moved back by more than this between passes looped or
    // was sought; forward by more than this, it was sought (one pass moves it
    // one poll, and a stalled pass a few).
    constexpr double kEventJumpSec = 0.25;
    constexpr double kEventSeekSec = 1.0;

    while (sequencer_running_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(kPollInterval);
        if (!sequencer_running_.load(std::memory_order_acquire)) break;

        poll_preview();
        fire_due_advances();

        struct PendingAction {
            SequencedItem item;
            enum class Kind {
                NaturalEnd,    // take_natural_end() returned true
                Crossfade,     // start next + fade out current
                BeginStopFade, // begin fading out (item stays until Stopped)
                StopFadeEnded, // stop-fade complete → fire end behavior
                StartNext,     // Start Next marker crossed: start next item,
                               // current keeps playing (or begins marker fade)
                SeamlessAdvance, // auto-advance end behaviour with no crossfade:
                                 // start next item a hair before out-point so
                                 // there's no audible gap; current plays its tail
                Cleanup,       // cue gone; restore ducking, no end behavior
            } kind;
        };
        std::vector<PendingAction> pending;
        // Events (#84) found this pass, and items whose scheduled-ahead
        // markers are void (paused, stopped, or the playhead jumped).
        std::vector<EventFire>   event_fires;
        std::vector<std::string> event_cancels;

        // Watch one item's transport and playhead for its events. Runs every
        // pass, before any check that might `continue`, so a pause or a stop
        // is seen whatever else the item is doing.
        const auto track_events = [&](SequencedItem& si, audio::TransportState ts,
                                      double pos) {
            const auto running = [](audio::TransportState t) {
                return t == audio::TransportState::Playing ||
                       t == audio::TransportState::FadingIn ||
                       t == audio::TransportState::FadingOut;
            };
            const bool was_running = running(si.last_transport);
            const bool is_running  = running(ts);
            if (si.last_pos >= 0.0) {
                if (was_running && ts == audio::TransportState::Paused) {
                    collect_event_fires(si, "pause", event_fires);
                    event_cancels.push_back(si.uuid);
                } else if (si.last_transport == audio::TransportState::Paused && is_running) {
                    collect_event_fires(si, "resume", event_fires);
                } else if ((was_running || si.last_transport == audio::TransportState::Paused) &&
                           ts == audio::TransportState::Stopped && !si.end_fired) {
                    // Stopped without the sequencer's say-so (Stop All, an
                    // engine-level stop): it ended all the same.
                    si.end_fired = true;
                    collect_event_fires(si, "end", event_fires);
                    event_cancels.push_back(si.uuid);
                }
                if (pos + kEventJumpSec < si.last_pos) {
                    // Looped or sought back: what's ahead of the playhead plays
                    // again, so it fires again (a once-per-play marker that
                    // already fired doesn't).
                    event_cancels.push_back(si.uuid);
                    for (auto& ev : si.events)
                        if (ev.trigger == "time" && !(ev.once && ev.triggered))
                            ev.triggered = ev.time < pos - 1e-3;
                } else if (pos > si.last_pos + kEventSeekSec) {
                    // Sought forward: markers jumped over did not play.
                    for (auto& ev : si.events)
                        if (ev.trigger == "time" && ev.time < pos - 1e-3) ev.triggered = true;
                }
            }
            si.last_transport = ts;
            si.last_pos       = pos;
            // Fading out under Stop All still counts as running, but the
            // operator has stopped the show: its markers don't fire.
            if (!is_running || si.stopped_by_stop_all) return;
            // Anything due before the next pass is scheduled now, for exactly
            // when it falls due; a late pass fires overdue markers at once.
            for (auto& ev : si.events) {
                if (ev.trigger != "time" || ev.triggered) continue;
                if (ev.time > pos + kEventLookaheadSec) continue;
                ev.triggered = true;
                event_fires.push_back({si.uuid, si.display_name, ev, "time",
                                       std::max(0.0, ev.time - pos), false, si.marker_chain});
            }
        };

        std::uint64_t pass_epoch = 0;
        {
            std::lock_guard slock{sequencer_mutex_};
            pass_epoch = sequencer_epoch_.load(std::memory_order_acquire);
            for (auto& si : sequenced_items_) {
                auto* pi = engine_.find_cue(si.cue_id);
                if (!pi) {
                    pending.push_back({si, PendingAction::Kind::Cleanup});
                    continue;
                }

                // Natural end takes priority over all timing checks.
                if (pi->take_natural_end()) {
                    pending.push_back({si, PendingAction::Kind::NaturalEnd});
                    continue;
                }

                const auto ts = pi->stats().transport;
                const double pos = pi->stats().playhead_seconds;
                track_events(si, ts, pos);

                // Stop-fade completed (transport settled to Stopped). Only a
                // fade that reached silence ends the cue: one cut short by
                // Stop All, a panic or another cue's stop-all ducking is a
                // stop, and must not start the next cue.
                if (ts == audio::TransportState::Stopped && si.stop_fade_triggered) {
                    pending.push_back({si, pi->take_fade_out_completed() && !si.stopped_by_stop_all
                                               ? PendingAction::Kind::StopFadeEnded
                                               : PendingAction::Kind::Cleanup});
                    continue;
                }

                // Stopped by something other than the sequencer or stop_item
                // (an engine-level stop): the cues it ducked come back too.
                if (ts == audio::TransportState::Stopped && si.duck_token != 0) {
                    ducks_.release(si.duck_token);
                    si.duck_token = 0;
                }

                // Start Next marker: fires once when the playhead crosses it,
                // independent of effective_end (it needs no known duration).
                if (!si.start_next_triggered && si.start_next_time > 0.0 &&
                    pos >= si.start_next_time) {
                    si.start_next_triggered = true;
                    pending.push_back({si, PendingAction::Kind::StartNext});
                    // The pending copy releases what it ducked.
                    si.duck_token = 0;
                    // A marker fade behaves like a begun stop-fade: when the
                    // transport settles to Stopped, the StopFadeEnded path
                    // removes the item (its advance is suppressed below).
                    if (si.start_next_fade_sec > 0.0)
                        si.stop_fade_triggered = true;
                }

                // Timing-based triggers only apply when we know the duration.
                if (si.effective_end <= 0.0) continue;
                const double remaining = si.effective_end - pos;

                if (!si.crossfade_triggered && si.crossfade_sec > 0.0 &&
                    remaining <= si.crossfade_sec && remaining > 0.0) {
                    si.crossfade_triggered = true;
                    pending.push_back({si, PendingAction::Kind::Crossfade});
                } else if (!si.stop_fade_triggered && si.stop_fade_sec > 0.0 &&
                           si.crossfade_sec <= 0.0 &&
                           remaining <= si.stop_fade_sec && remaining > 0.0) {
                    si.stop_fade_triggered = true;
                    pending.push_back({si, PendingAction::Kind::BeginStopFade});
                } else if (!si.advance_triggered && !si.start_next_triggered &&
                           si.crossfade_sec <= 0.0 && si.stop_fade_sec <= 0.0 &&
                           si.start_next_time <= 0.0 &&
                           si.advance_delay_sec <= 0.0 &&
                           (si.end_action == "next" ||
                            si.end_action == "goto-item" ||
                            si.end_action == "goto-index") &&
                           remaining <= kSeamlessLeadSec && remaining > 0.0) {
                    // Seamless auto-advance: start the next cue a hair before this
                    // one's out-point so there's no audible gap. Mark the item so
                    // its natural end doesn't advance a second time (reuse the
                    // start_next suppression path in handle_item_ended). The
                    // pending copy releases what it ducked.
                    si.advance_triggered   = true;
                    si.start_next_triggered = true;
                    pending.push_back({si, PendingAction::Kind::SeamlessAdvance});
                    si.duck_token = 0;
                }
            }

            // Remove terminal items while the lock is held.
            for (const auto& p : pending) {
                const bool terminal =
                    p.kind == PendingAction::Kind::NaturalEnd  ||
                    p.kind == PendingAction::Kind::Crossfade   ||
                    p.kind == PendingAction::Kind::StopFadeEnded ||
                    p.kind == PendingAction::Kind::Cleanup;
                if (terminal) {
                    for (auto it = sequenced_items_.begin(); it != sequenced_items_.end();) {
                        if (it->uuid != p.item.uuid) { ++it; continue; }
                        if (!it->end_fired) {
                            it->end_fired = true;
                            collect_event_fires(*it, "end", event_fires);
                        }
                        it = sequenced_items_.erase(it);
                    }
                }
                // BeginStopFade items stay until they reach the Stopped state.
            }
        }

        // Another show opened while this pass was looking at the last one:
        // everything collected above belongs to a show that is gone.
        if (sequencer_epoch_.load(std::memory_order_acquire) != pass_epoch) continue;

        // Events first, cancels before fires: a loop both voids what was
        // scheduled and re-schedules what is ahead in the same pass.
        for (const auto& u : event_cancels) {
            const auto dropped = events_->cancel_item(u);
            if (dropped.empty()) continue;
            // A marker the cancel caught never fired. Still ahead of the
            // playhead, it is re-armed and resume fires it on its mark;
            // otherwise a pause just before it came due would lose it for
            // good. Already behind it, the audio reached it first: fire now.
            std::lock_guard slock{sequencer_mutex_};
            for (auto& si : sequenced_items_) {
                if (si.uuid != u || si.stopped_by_stop_all) continue;
                for (auto& ev : si.events)
                    for (const auto& d : dropped) {
                        if (d.trigger != "time" || ev.trigger != "time" ||
                            ev.id != d.event_id || ev.time != d.time)
                            continue;
                        if (ev.time >= si.last_pos - 1e-3) ev.triggered = false;
                        else event_fires.push_back({si.uuid, si.display_name, ev, "time", 0.0,
                                                    false, si.marker_chain});
                    }
            }
        }
        dispatch_event_fires(std::move(event_fires));

        // Execute pending actions with the sequencer lock released. Each action
        // is wrapped so a single failure (e.g. malformed end-behaviour data)
        // can never escape and tear down the sequencer thread — that would
        // silently disable all future end behaviours / auto-advance.
        for (const auto& p : pending) {
          try {
            switch (p.kind) {
            case PendingAction::Kind::NaturalEnd:
            case PendingAction::Kind::StopFadeEnded:
                handle_item_ended(p.item);
                break;

            case PendingAction::Kind::Crossfade: {
                // Restore ducked gains so the new cue's ducking applies fresh.
                ducks_.release(p.item.duck_token);
                // Fade out the old cue over the crossfade window.
                if (auto* pi = engine_.find_cue(p.item.cue_id)) {
                    pi->stop_with_fade(std::chrono::milliseconds{
                        static_cast<long long>(p.item.crossfade_sec * 1000.0)});
                }
                // Start the next cue (it will register itself with the sequencer).
                // Honour user-set Up Next override, same as handle_item_ended.
                std::string next_uuid;
                {
                    std::lock_guard lock{mutex_};
                    if (!next_item_override_.empty()) {
                        next_uuid = std::move(next_item_override_);
                        next_item_override_.clear(); next_item_override_manual_ = false;
                    } else {
                        next_uuid = resolve_next_item_locked(p.item.uuid);
                    }
                }
                // Fade the incoming cue IN over the crossfade window, and
                // exclude the outgoing cue from the incoming item's ducking so
                // its engine-owned fade-out (started just above) isn't hard-cut.
                // Skip if the operator already started the next item manually —
                // restarting it mid-play is never what a crossfade means.
                if (!next_uuid.empty()) {
                    if (item_on_air(next_uuid)) {
                        Logger::playback("CROSSFADE: next item '{}' already "
                                         "on air — not restarting", next_uuid);
                    } else {
                        RunTabScope run{p.item.run_tab};
                        trigger_item(next_uuid, p.item.crossfade_sec, p.item.cue_id);
                    }
                }
                break;
            }

            case PendingAction::Kind::StartNext: {
                // Restore gains this cue ducked so the incoming cue's own
                // ducking applies fresh (mirrors the Crossfade path).
                ducks_.release(p.item.duck_token);
                // Optional radio-style tail: begin fading this cue out at
                // the marker (over its fadeOutDuration). Without it the cue
                // simply plays on to its natural end underneath the next one.
                if (p.item.start_next_fade_sec > 0.0) {
                    if (auto* pi = engine_.find_cue(p.item.cue_id)) {
                        pi->stop_with_fade(std::chrono::milliseconds{
                            static_cast<long long>(
                                p.item.start_next_fade_sec * 1000.0)});
                    }
                }
                // Start the next cue at its own volume and fades. Honour a
                // user-set Up Next override, same as handle_item_ended.
                std::string next_uuid;
                {
                    std::lock_guard lock{mutex_};
                    if (!next_item_override_.empty()) {
                        next_uuid = std::move(next_item_override_);
                        next_item_override_.clear(); next_item_override_manual_ = false;
                    } else {
                        next_uuid = resolve_next_item_locked(p.item.uuid);
                    }
                }
                // Exclude the outgoing cue from the incoming item's ducking
                // so it keeps playing (or finishes its marker fade) underneath
                // instead of being hard-cut by a stop-all ducking mode.
                // Skip if the operator already started the next item manually.
                if (!next_uuid.empty()) {
                    if (item_on_air(next_uuid)) {
                        Logger::playback("START NEXT: next item '{}' already "
                                         "on air — not restarting", next_uuid);
                    } else {
                        RunTabScope run{p.item.run_tab};
                        trigger_item(next_uuid, -1.0, p.item.cue_id);
                    }
                }
                break;
            }

            case PendingAction::Kind::SeamlessAdvance: {
                // Restore gains this cue ducked so the incoming cue's own
                // ducking applies fresh (mirrors Crossfade / StartNext).
                ducks_.release(p.item.duck_token);
                // Resolve the advance target (consumes an Up-Next override for
                // the "next" case) and start it now. The outgoing cue keeps
                // playing its short tail to its natural end, where it stops
                // itself; excluding it from the incoming cue's ducking prevents
                // a hard cut, so the boundary has no gap.
                const std::string next_uuid = resolve_advance_target(p.item);
                if (!next_uuid.empty()) {
                    if (item_on_air(next_uuid)) {
                        Logger::playback("SEAMLESS ADVANCE: next item '{}' already "
                                         "on air — not restarting", next_uuid);
                    } else {
                        RunTabScope run{p.item.run_tab};
                        trigger_item(next_uuid, -1.0, p.item.cue_id);
                    }
                }
                break;
            }

            case PendingAction::Kind::BeginStopFade:
                if (auto* pi = engine_.find_cue(p.item.cue_id)) {
                    pi->stop_with_fade(std::chrono::milliseconds{
                        static_cast<long long>(p.item.stop_fade_sec * 1000.0)});
                }
                break;

            case PendingAction::Kind::Cleanup:
                ducks_.release(p.item.duck_token);
                break;

            }
          } catch (const std::exception& e) {
            Logger::warn("sequencer action (item '{}') threw: {}", p.item.uuid, e.what());
          }
        }
    }
}

// ---------------------------------------------------------------------------
// Event system (#84). The sequencer decides when an item's events fire; this
// turns them into dispatcher jobs (connection resolved, placeholders filled).
// ---------------------------------------------------------------------------
void ProjectState::collect_event_fires(const SequencedItem& si, const std::string& trigger,
                                       std::vector<EventFire>& out) {
    for (const auto& ev : si.events)
        if (ev.trigger == trigger)
            out.push_back({si.uuid, si.display_name, ev, trigger, 0.0, si.stopped_by_stop_all});
}

std::optional<events::Job> ProjectState::make_event_job_locked(
        const events::ItemEvent& ev, const json* draft_connection,
        events::FireContext ctx, std::string& why) const {
    if (!events_->find(ev.plugin)) {
        why = "unknown plugin '" + ev.plugin + "'";
        return std::nullopt;
    }
    events::Job job;
    job.plugin = ev.plugin;
    job.action = ev.action;
    json options = ev.options;
    if (events_->plugin_needs_connection(ev.plugin)) {
        const json* conn = nullptr;
        if (draft_connection && draft_connection->is_object()) {
            conn = draft_connection;
        } else if (document_.contains("eventConnections") &&
                   document_["eventConnections"].is_array()) {
            for (const auto& c : document_["eventConnections"])
                if (c.is_object() && c.value("id", std::string{}) == ev.connection_id) {
                    conn = &c;
                    break;
                }
        }
        if (!conn) {
            why = ev.connection_id.empty() ? "no connection chosen" : "connection not found";
            return std::nullopt;
        }
        if (!conn->value("enabled", true)) {
            why = "connection '" + conn->value("name", std::string{}) + "' is disabled";
            return std::nullopt;
        }
        if (conn->value("plugin", ev.plugin) != ev.plugin) {
            why = "connection is for another plugin";
            return std::nullopt;
        }
        job.connection_id = conn->value("id", std::string{});
        if (conn->contains("config") && (*conn)["config"].is_object()) {
            job.connection = events::substitute((*conn)["config"], ctx);
            // Where a connection goes is the connection's, never a cue's: a
            // placeholder in its address would let whoever names a cue steer
            // the connection's credentials (R2-21).
            if ((*conn)["config"].contains("baseUrl"))
                job.connection["baseUrl"] = (*conn)["config"]["baseUrl"];
        }
        if (!ev.preset_id.empty()) {
            const json* preset = nullptr;
            if (conn->contains("presets") && (*conn)["presets"].is_array()) {
                for (const auto& p : (*conn)["presets"]) {
                    if (p.is_object() && p.value("id", std::string{}) == ev.preset_id) {
                        preset = &p;
                        break;
                    }
                }
            }
            if (!preset) {
                why = "preset not found on this connection";
                return std::nullopt;
            }
            job.action = preset->value("action", std::string{});
            // The event's own options, if any, override single fields.
            options = preset->contains("options") && (*preset)["options"].is_object()
                          ? (*preset)["options"] : json::object();
            if (ev.options.is_object()) {
                for (auto it = ev.options.begin(); it != ev.options.end(); ++it)
                    options[it.key()] = it.value();
            }
        }
    }
    job.options = events::substitute(options, ctx);
    job.ctx     = std::move(ctx);
    return job;
}

void ProjectState::dispatch_event_fires(std::vector<EventFire> fires) {
    if (fires.empty()) return;
    const auto now = events::Dispatcher::Clock::now();
    struct Queued {
        events::Job                          job;
        events::Dispatcher::Clock::time_point when;
        std::function<events::Due()>         check;
    };
    std::vector<Queued> jobs;
    std::vector<json> failures;
    {
        std::lock_guard lock{mutex_};
        for (auto& f : fires) {
            events::FireContext ctx{f.item_uuid, f.item_name, f.event.id, f.trigger,
                                    f.trigger == "time" ? f.event.time : 0.0,
                                    events::current_chain()};
            // A marker fires from the sequencer, which is executing no job, so
            // what started this cue is on the cue. Without it, two cues whose
            // markers play each other restart one another for ever.
            if (f.trigger == "time" && ctx.chain.empty()) ctx.chain = f.marker_chain;
            std::string why;
            std::optional<events::Job> job;
            // A cue restarted by its own chain of events (one that plays a
            // group holding it, say) would restart it again: its start events
            // stop here. play-item refuses the direct case before it plays.
            if (f.trigger == "start" &&
                std::find(ctx.chain.begin(), ctx.chain.end(), f.item_uuid) != ctx.chain.end()) {
                why = "its own events restarted it, so its start events would loop";
            } else if (f.after_stop_all && f.event.plugin == "liveplay" &&
                       (f.event.action == "play-item" || f.event.action == "resume-item")) {
                why = "Stop All stopped this cue, so its events don't start another";
            } else {
                ctx.chain.push_back(f.item_uuid);
                job = make_event_job_locked(f.event, nullptr, ctx, why);
            }
            if (!job) {
                Logger::warn("EVENT: {} '{}' {}/{} skipped: {}", f.trigger, f.item_name,
                             f.event.plugin, f.event.action, why);
                failures.push_back(json{{"itemUuid", f.item_uuid}, {"eventId", f.event.id},
                                        {"trigger", f.trigger}, {"plugin", f.event.plugin},
                                        {"action", f.event.action}, {"ok", false},
                                        {"error", why}});
                continue;
            }
            const auto delay = std::chrono::duration_cast<events::Dispatcher::Clock::duration>(
                std::chrono::duration<double>(f.delay_sec));
            // A marker scheduled ahead fires only if its cue is still running
            // when it comes due, or paused after reaching it. A pause short of
            // the mark holds it until the sequencer's next pass notices,
            // cancels and re-arms it.
            std::function<events::Due()> check;
            if (f.trigger == "time" && f.delay_sec > 0.0) {
                if (auto c = item_uuid_to_cue_.find(f.item_uuid); c != item_uuid_to_cue_.end()) {
                    check = [this, cue = c->second, mark = f.event.time] {
                        const auto pi = engine_.find_cue_shared(cue);
                        if (!pi) return events::Due::Drop;
                        const auto st = pi->stats();
                        switch (st.transport) {
                            case audio::TransportState::Paused:
                                return st.playhead_seconds >= mark - 1e-3 ? events::Due::Fire
                                                                          : events::Due::Hold;
                            case audio::TransportState::Stopped: return events::Due::Drop;
                            default:                             return events::Due::Fire;
                        }
                    };
                }
            }
            jobs.push_back({std::move(*job),
                            f.delay_sec > 0.0 ? now + delay : events::Dispatcher::Clock::time_point{},
                            std::move(check)});
        }
    }
    for (auto& q : jobs) events_->enqueue(std::move(q.job), q.when, std::move(q.check));
    if (!failures.empty()) {
        std::function<void(const json&)> cb;
        {
            std::lock_guard lock{mutex_};
            cb = event_fired_broadcaster_;
        }
        if (cb) for (const auto& f : failures) cb(f);
    }
}

json ProjectState::event_plugins() const { return events_->plugins_json(); }

json ProjectState::event_connections() const {
    std::lock_guard lock{mutex_};
    return connections_with_auth_locked();
}

json ProjectState::connections_with_auth_locked() const {
    json list = document_.contains("eventConnections") && document_["eventConnections"].is_array()
                    ? document_["eventConnections"] : json::array();
    for (auto& c : list) {
        if (!c.is_object()) continue;
        if (auto a = connection_auth_.find(str_of(c, "id")); a != connection_auth_.end())
            c["auth"] = a->second;
    }
    return list;
}

void ProjectState::refresh_connection_auth_locked(const json& before) {
    // Which connections hold a secret that can't be sent: sealed by another
    // machine's key, or a mask nothing could put a value back for.
    std::set<std::string> unusable;
    std::map<std::string, std::string> secrets_now;   // id → every secret text, joined
    for_each_http_headers(document_, [&](json& text, const std::string& id) {
        if (id.empty()) return;
        const std::string t = text.get<std::string>();
        if (secrets::has_unusable_secret(t)) unusable.insert(id);
        secrets_now[id] += t + "\n";
    });
    std::map<std::string, std::string> secrets_before;
    if (before.is_object()) {
        json copy = before;
        for_each_http_headers(copy, [&](json& text, const std::string& id) {
            if (!id.empty()) secrets_before[id] += text.get<std::string>() + "\n";
        });
    }
    for (auto it = connection_auth_.begin(); it != connection_auth_.end();) {
        const bool rejected_and_changed = it->second == "rejected" && before.is_object() &&
                                          secrets_before[it->first] != secrets_now[it->first];
        if ((it->second == "missing" && !unusable.count(it->first)) || rejected_and_changed)
            it = connection_auth_.erase(it);
        else
            ++it;
    }
    for (const auto& id : unusable) connection_auth_[id] = "missing";
}

int ProjectState::seal_secrets(json& doc) {
    // Each value is bound to its connection, that connection's address and
    // its header name (R2-02), so a sealed value copied anywhere else is
    // useless. One that can't be sealed is left out (a mask), never written in
    // plain text (R2-03): the show then asks for it when it is next opened.
    const auto dests = destinations_of(doc);
    int unsealed = 0;
    for_each_http_headers(doc, [&](json& text, const std::string& id) {
        const auto d = dests.find(id);
        const std::string base = d == dests.end() ? std::string{} : d->second.second;
        text = secrets::map_secret_values(text.get<std::string>(),
                                          [&](const std::string& v, const std::string& name) {
            if (secrets::is_sealed(v)) return v;
            const auto sealed = secrets::seal(v, secrets::seal_binding(id, base, name));
            if (sealed) return *sealed;
            ++unsealed;
            return std::string{secrets::kMask};
        });
    });
    return unsealed;
}

void ProjectState::open_secrets(json& doc) {
    const auto dests = destinations_of(doc);
    for_each_http_headers(doc, [&](json& text, const std::string& id) {
        const auto d = dests.find(id);
        const std::string base = d == dests.end() ? std::string{} : d->second.second;
        text = secrets::map_secret_values(text.get<std::string>(),
                                          [&](const std::string& v, const std::string& name) {
            if (!secrets::is_sealed(v)) return v;
            const auto plain = secrets::open(v, secrets::seal_binding(id, base, name));
            return plain ? *plain : v;
        });
    });
}

void ProjectState::refresh_connection_auth() {
    std::function<void(const json&)> cb;
    json list;
    {
        std::lock_guard lock{mutex_};
        const auto before = connection_auth_;
        refresh_connection_auth_locked();
        if (before == connection_auth_) return;
        cb   = connections_broadcaster_;
        list = connections_with_auth_locked();
    }
    if (cb) cb(list);
}

void ProjectState::set_connections_broadcaster(std::function<void(const json&)> cb) {
    std::lock_guard lock{mutex_};
    connections_broadcaster_ = std::move(cb);
}

json ProjectState::redact_event_connections(json connections) {
    mask_secrets(connections, /*all_values=*/true);
    return connections;
}

void ProjectState::mask_secrets(json& j, bool all_values) {
    if (j.is_array()) {
        for (auto& x : j) mask_secrets(x, all_values);
        return;
    }
    if (!j.is_object()) return;
    const bool http = str_of(j, "plugin") == "http";
    for (auto it = j.begin(); it != j.end(); ++it) {
        json& v = it.value();
        if (http && (it.key() == "config" || it.key() == "options") && v.is_object()) {
            if (auto h = v.find("headers"); h != v.end() && h->is_string())
                *h = secrets::mask_headers(h->get<std::string>(), all_values);
        } else if (http && it.key() == "presets" && v.is_array()) {
            for (auto& p : v) {
                if (!p.is_object()) continue;
                if (auto o = p.find("options"); o != p.end() && o->is_object())
                    if (auto h = o->find("headers"); h != o->end() && h->is_string())
                        *h = secrets::mask_headers(h->get<std::string>(), all_values);
            }
        } else if (v.is_structured()) {
            mask_secrets(v, all_values);
        }
    }
}

bool ProjectState::may_hold_secrets(const std::string& serialized) {
    return serialized.find("\"headers\"") != std::string::npos;
}

json ProjectState::set_event_connections(const json& connections_in) {
    json connections = connections_in;
    neutralise_sealed(connections);
    std::lock_guard lock{mutex_};
    remember_event_secrets(document_, recent_event_secrets_);
    json clean = clean_event_connections(
        connections, document_.value("eventConnections", json::array()));
    // A preset made from an event ("Save as preset") carries the masked
    // credential its client was shown, under a new preset id. Within the same
    // connection, still going where it went, the event's or another preset's
    // value is the one meant.
    {
        std::unordered_map<std::string, std::vector<std::string>> known;   // connection → header texts
        for_each_http_headers(document_, [&](json& text, const std::string& id) {
            if (!id.empty()) known[id].push_back(text.get<std::string>());
        });
        const json stored = document_.value("eventConnections", json::array());
        for (auto& c : clean) {
            if (!c.is_object() || str_of(c, "plugin") != "http" || !c.contains("presets")) continue;
            const std::string id = str_of(c, "id");
            bool same_destination = false;
            for (const auto& old : stored)
                if (str_of(old, "id") == id) same_destination = base_url_of(old) == base_url_of(c);
            if (!same_destination) continue;
            for (auto& preset : c["presets"]) {
                if (!preset.is_object() || !preset.contains("options") || !preset["options"].is_object())
                    continue;
                auto h = preset["options"].find("headers");
                if (h == preset["options"].end() || !h->is_string()) continue;
                std::string text = h->get<std::string>();
                for (const auto& candidate : known[id]) {
                    if (text.find(secrets::kMask) == std::string::npos) break;
                    text = secrets::restore_headers(text, candidate);
                }
                *h = text;
            }
        }
    }
    const json before = json{{"eventConnections", document_.value("eventConnections", json::array())}};
    // A connection pointed somewhere else, removed, or made into another
    // plugin takes its events' own credentials with it (R2-01): those events
    // ask for a sign-in, as they would on another machine.
    if (const int n = mask_moved_event_secrets(document_, before["eventConnections"], clean))
        Logger::info("Events: {} event header set(s) need their credentials again: their "
                     "connection's address changed or it was removed", n);
    document_["eventConnections"] = clean;
    // New credentials for a connection that was asking for them clear its
    // sign-in prompt; one still missing keeps it.
    refresh_connection_auth_locked(before);
    return connections_with_auth_locked();
}

events::Result ProjectState::test_event(const json& event, const json& draft_in,
                                        const std::string& item_uuid) {
    // The editor's draft is what its client was shown: masked secrets mean
    // the stored values, for the connection and for the event alike.
    json draft_connection = draft_in;
    json event_in = json{{"events", json::array({event})}};
    neutralise_sealed(draft_connection);
    neutralise_sealed(event_in);
    {
        std::lock_guard lock{mutex_};
        if (draft_connection.is_object()) {
            json one = clean_event_connections(json::array({draft_connection}),
                                               document_.value("eventConnections", json::array()));
            if (!one.empty()) draft_connection = one[0];
        }
        // A draft connection is where this test goes: the event's secrets
        // follow only if that is still the stored connection's destination.
        json new_doc = json{{"eventConnections", document_.value("eventConnections", json::array())}};
        if (draft_connection.is_object()) {
            for (auto& c : new_doc["eventConnections"])
                if (str_of(c, "id") == str_of(draft_connection, "id")) c = draft_connection;
        }
        restore_item_secrets(event_in, document_, new_doc, &recent_event_secrets_);
    }
    json wrapped = json::array({event_in["events"][0]});
    if (wrapped[0].is_object()) {
        // A test fires whatever the editor shows, whatever its trigger.
        wrapped[0]["enabled"] = true;
        if (!wrapped[0].contains("trigger")) wrapped[0]["trigger"] = "start";
    }
    const auto parsed = events::ItemEvent::parse_list(wrapped);
    if (parsed.empty()) return events::Result::fail("event needs a plugin and an action");

    std::optional<events::Job> job;
    std::string why;
    {
        std::lock_guard lock{mutex_};
        std::string name;
        if (!item_uuid.empty()) {
            for_each_item(document_, [&](json& it, const std::string&) {
                if (it.value("uuid", std::string{}) == item_uuid)
                    name = it.value("displayName", std::string{});
            });
        }
        events::FireContext ctx{item_uuid, name, parsed[0].id, "test", parsed[0].time};
        if (!item_uuid.empty()) ctx.chain.push_back(item_uuid);
        job = make_event_job_locked(parsed[0],
                                    draft_connection.is_object() ? &draft_connection : nullptr,
                                    std::move(ctx), why);
    }
    if (!job) return events::Result::fail(why);
    return events_->run_now(*job);
}

json ProjectState::event_options(const std::string& plugin, const std::string& source,
                                 const std::string& connection_id, const json& draft_connection,
                                 const json& values) {
    auto* p = events_->find(plugin);
    if (!p) return json{{"options", json::array()}, {"error", "unknown plugin '" + plugin + "'"}};
    json config = json::object();
    if (draft_connection.is_object()) {
        if (draft_connection.contains("config") && draft_connection["config"].is_object())
            config = draft_connection["config"];
    } else if (!connection_id.empty()) {
        std::lock_guard lock{mutex_};
        if (document_.contains("eventConnections") && document_["eventConnections"].is_array())
            for (const auto& c : document_["eventConnections"])
                if (c.is_object() && c.value("id", std::string{}) == connection_id &&
                    c.contains("config") && c["config"].is_object())
                    config = c["config"];
    }
    // Outside the lock: the plugin may wait on the network.
    events::OptionsResult r;
    try { r = p->options(source, config, values.is_object() ? values : json::object()); }
    catch (const std::exception& e) { r.error = e.what(); }
    json out{{"options", r.options.is_array() ? r.options : json::array()}};
    if (!r.error.empty()) out["error"] = r.error;
    return out;
}

json ProjectState::event_discover(const std::string& plugin, std::chrono::milliseconds budget) {
    auto* p = events_->find(plugin);
    json out = json::array();
    if (!p) return out;
    try {
        for (const auto& d : p->discover(budget))
            out.push_back(json{{"label", d.label}, {"name", d.name}, {"config", d.config}});
    } catch (const std::exception& e) {
        Logger::warn("events: '{}' discovery failed: {}", plugin, e.what());
    }
    return out;
}

// ---- The Remote pane -----------------------------------------------------------
namespace {
// The connection `id` in `doc`, or nullptr.
const json* find_connection(const json& doc, const std::string& id) {
    const auto conns = doc.find("eventConnections");
    if (conns == doc.end() || !conns->is_array()) return nullptr;
    for (const auto& c : *conns)
        if (c.is_object() && c.value("id", std::string{}) == id) return &c;
    return nullptr;
}

// Why a control can't use this connection, or "" when it can.
std::string remote_refusal(const json* conn) {
    if (!conn) return "connection not found";
    const std::string name = conn->value("name", std::string{});
    if (!conn->value("enabled", true)) return "connection '" + name + "' is disabled";
    if (!conn->value("remote", false)) return "connection '" + name + "' isn't enabled for Remote control";
    return {};
}
} // namespace

json ProjectState::remote_layout() const {
    std::lock_guard lock{mutex_};
    return remote::clean(document_.value("remote", json::object()));
}

json ProjectState::set_remote_layout(const json& layout) {
    std::lock_guard lock{mutex_};
    document_["remote"] = remote::clean(layout);
    return document_["remote"];
}

std::optional<RemoteLevels::Ref> ProjectState::remote_level_ref_locked(const json& control,
                                                                       std::string& why) const {
    const std::string connection_id = control.value("connectionId", std::string{});
    const json* conn = find_connection(document_, connection_id);
    if (why = remote_refusal(conn); !why.empty()) return std::nullopt;
    const std::string plugin = conn->value("plugin", std::string{});
    const std::string kind = control.value("level", std::string{});
    const auto kinds = level_kinds_.find(plugin);
    if (kinds == level_kinds_.end() || !kinds->second.count(kind)) {
        why = kind.empty() ? "no level chosen" : "'" + plugin + "' has no level '" + kind + "'";
        return std::nullopt;
    }
    RemoteLevels::Ref ref;
    ref.control_id    = control.value("id", std::string{});
    ref.connection_id = connection_id;
    ref.plugin        = events_->find(plugin);
    if (!ref.plugin) { why = "unknown plugin '" + plugin + "'"; return std::nullopt; }
    if (conn->contains("config") && (*conn)["config"].is_object()) ref.connection = (*conn)["config"];
    ref.target.kind    = kind;
    ref.target.options = control.contains("options") && control["options"].is_object()
                             ? control["options"] : json::object();
    const auto& schema = kinds->second.at(kind);
    ref.feedback       = schema.feedback;
    if (const auto cap = ref.connection.find(schema.max_from);
        cap != ref.connection.end() && cap->is_number())
        ref.max_db = cap->get<double>();
    return ref;
}

events::Result ProjectState::fire_remote(const std::string& control_id) {
    std::vector<events::Job> jobs;
    std::string first_error;
    {
        std::lock_guard lock{mutex_};
        const json layout = remote::clean(document_.value("remote", json::object()));
        const json* control = remote::find_control(layout, control_id);
        if (!control) return events::Result::fail("no such control");
        if (control->value("kind", std::string{}) != "action")
            return events::Result::fail("this control isn't a button");
        const auto& steps = (*control)["steps"];
        if (steps.empty()) return events::Result::fail("this button has nothing to do yet");
        const std::string label = control->value("label", std::string{});
        int n = 0;
        for (const auto& step : steps) {
            const std::string step_id = control_id + "#" + std::to_string(++n);
            const std::string connection_id = step.value("connectionId", std::string{});
            const json* conn = find_connection(document_, connection_id);
            std::string why = remote_refusal(conn);
            std::optional<events::Job> job;
            if (why.empty()) {
                // The step as an event of its connection's plugin, so presets,
                // placeholders and the connection checks are the events' own.
                json ev{{"id", step_id}, {"trigger", "start"}, {"enabled", true},
                        {"plugin", conn->value("plugin", std::string{})},
                        {"action", step.value("action", std::string{})},
                        {"connectionId", connection_id},
                        {"options", step.value("options", json::object())}};
                if (step.contains("presetId")) ev["presetId"] = step["presetId"];
                const auto parsed = events::ItemEvent::parse_list(json::array({ev}));
                if (parsed.empty()) {
                    why = "step " + std::to_string(n) + " has no action";
                } else {
                    // {item.name} is the button's label; {trigger} says "remote".
                    events::FireContext ctx;
                    ctx.item_name = label;
                    ctx.event_id  = step_id;
                    ctx.trigger   = "remote";
                    job = make_event_job_locked(parsed[0], nullptr, std::move(ctx), why);
                }
            }
            if (job) jobs.push_back(std::move(*job));
            else if (first_error.empty()) first_error = why;
        }
    }
    // Outside the lock: a step may wait on the network (bounded by its plugin).
    for (const auto& job : jobs) {
        const auto r = events_->run_now(job);
        if (!r.ok && first_error.empty()) first_error = r.error;
    }
    if (!first_error.empty()) {
        Logger::warn("Remote: '{}' fired with a failure: {}", control_id, first_error);
        return events::Result::fail(first_error);
    }
    return {};
}

void ProjectState::set_remote_level(const std::string& control_id, std::optional<double> db,
                                    std::optional<bool> muted,
                                    const std::string& client, std::int64_t seq) {
    if (remote_levels_) remote_levels_->set(control_id, db, muted, client, seq);
}

json ProjectState::watch_remote_levels(bool on) {
    if (!remote_levels_) return nullptr;
    remote_levels_->watch(on);
    return on ? remote_levels_->snapshot() : json(nullptr);
}

json ProjectState::remote_levels_snapshot() const {
    return remote_levels_ ? remote_levels_->snapshot() : json(nullptr);
}

void ProjectState::set_remote_levels_broadcaster(std::function<void(const json&)> cb) {
    if (remote_levels_) remote_levels_->set_broadcaster(std::move(cb));
}

// ---- Verbs for the LivePlay event plugin -------------------------------------
// These run on event threads, with no lock held, while a media swap or a show
// load can unload the cue: each holds its own reference for as long as it uses it.
bool ProjectState::pause_item(const std::string& uuid) {
    const auto cue = item_to_cue_id(uuid);
    const auto pi = cue ? engine_.find_cue_shared(*cue) : nullptr;
    if (!pi) return false;
    pi->pause();
    return true;
}

bool ProjectState::resume_item(const std::string& uuid) {
    const auto cue = item_to_cue_id(uuid);
    const auto pi = cue ? engine_.find_cue_shared(*cue) : nullptr;
    if (!pi) return false;
    pi->resume();
    return true;
}

namespace {
// An item's own volume (linear in the document) as dB.
double item_volume_db(const json& item) {
    const double lin = json_get_or(item, "volume", 1.0);
    return lin <= 0.0001 ? -120.0 : 20.0 * std::log10(lin);
}
} // namespace

std::optional<double> ProjectState::cue_level_offset_db(const std::string& uuid) {
    const auto cue = item_to_cue_id(uuid);
    const auto pi = cue ? engine_.find_cue_shared(*cue) : nullptr;
    if (!pi || pi->stats().transport == audio::TransportState::Stopped) return std::nullopt;
    double base = 0.0;
    {
        std::lock_guard lock{mutex_};
        for_each_item(document_, [&](json& it, const std::string&) {
            if (it.value("uuid", std::string{}) == uuid) base = item_volume_db(it);
        });
    }
    return ducks_.own_level(*cue).value_or(pi->gain_db()) - base;
}

bool ProjectState::set_cue_level_offset_db(const std::string& uuid, double offset_db) {
    const auto cue = item_to_cue_id(uuid);
    const auto pi = cue ? engine_.find_cue_shared(*cue) : nullptr;
    if (!pi) return false;
    double base = 0.0;
    {
        std::lock_guard lock{mutex_};
        for_each_item(document_, [&](json& it, const std::string&) {
            if (it.value("uuid", std::string{}) == uuid) base = item_volume_db(it);
        });
    }
    ducks_.set_own_level(*cue, static_cast<float>(std::max(-120.0, base + offset_db)),
                         audio::PlaybackItem::kDefaultGainRamp);
    return true;
}

bool ProjectState::set_bus_gain_live(const std::string& id, float db) {
    const auto strip = bus_strip(id);
    const auto m = strip.empty() ? nullptr : engine_.find_mixer_channel_shared(strip);
    if (!m) return false;
    m->set_gain_db(db);
    return true;
}

json ProjectState::buses_document() const {
    std::lock_guard lock{mutex_};
    return document_.contains("buses") ? document_["buses"] : json::array();
}

std::vector<std::string> ProjectState::output_names() const {
    std::vector<std::string> names = OutputMap::builtin_names();
    for (const auto& n : outputs_.names())
        if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);
    return names;
}

double ProjectState::master_gain_db() const { return engine_.master_gain_db(); }

void ProjectState::set_master_gain_db(float db, bool notify) {
    engine_.set_master_gain_db(db);
    if (notify)
        notify_clients(json{{"type", "doc_patch"}, {"op", "master_gain_changed"},
                            {"db", engine_.master_gain_db()}});
}

void ProjectState::notify_clients(const json& patch) {
    std::function<void(const json&)> cb;
    {
        std::lock_guard lock{mutex_};
        cb = ui_state_broadcaster_;
    }
    if (cb) cb(patch);
}

void ProjectState::set_event_fired_broadcaster(std::function<void(const json&)> cb) {
    std::lock_guard lock{mutex_};
    event_fired_broadcaster_ = std::move(cb);
}

bool ProjectState::item_on_air(const std::string& uuid) {
    audio::CueId cue;
    {
        std::lock_guard lock{mutex_};
        auto it = item_uuid_to_cue_.find(uuid);
        if (it == item_uuid_to_cue_.end()) return false;
        cue = it->second;
    }
    if (auto* pi = engine_.find_cue(cue)) {
        const auto ts = pi->stats().transport;
        return ts == audio::TransportState::Playing  ||
               ts == audio::TransportState::FadingIn ||
               ts == audio::TransportState::Paused;
    }
    return false;
}

std::string ProjectState::resolve_advance_target(const SequencedItem& item) {
    if (item.end_action == "next") {
        std::lock_guard lock{mutex_};
        if (!next_item_override_.empty()) {
            std::string u = std::move(next_item_override_);
            next_item_override_.clear(); next_item_override_manual_ = false;
            return u;
        }
        return resolve_next_item_locked(item.uuid);
    }
    if (item.end_action == "goto-item") {
        return item.goto_target_uuid;
    }
    if (item.end_action == "goto-index" && !item.goto_target_index.empty()) {
        std::lock_guard lock{mutex_};
        return resolve_index_path_locked(item.goto_target_index);
    }
    return {};
}

// ---------------------------------------------------------------------------
// Server-authoritative "Up Next" arming for cues with no end behaviour (#28).
// Mirrors the logic that used to live in the client's useAudioEngine so that,
// with multiple clients connected, the next-item arming is decided once by the
// authoritative server and fanned out to every client via next_item_set.
// ---------------------------------------------------------------------------
void ProjectState::arm_next_after_stop(const std::string& stopped_uuid,
                                       bool was_manual) {
    if (stopped_uuid.empty()) return;

    std::string next_to_arm;
    {
        std::lock_guard lock{mutex_};

        // Setting gate (default ON — undefined/true both enable).
        if (document_.contains("settings") && document_["settings"].is_object()) {
            const auto& s = document_["settings"];
            if (s.contains("autoCueNextWithoutEndBehavior") &&
                s["autoCueNextWithoutEndBehavior"].is_boolean() &&
                !s["autoCueNextWithoutEndBehavior"].get<bool>()) return;
        }

        // An arming the OPERATOR made wins — never clobber it. An arming the
        // server derived itself is fair game: it goes stale as soon as playback
        // moves somewhere it didn't predict (most visibly when the operator
        // jumps into a group, where the old blanket "any arming wins" check
        // meant the group's 2nd child was never armed once its 1st finished).
        if (!next_item_override_.empty() && next_item_override_manual_) return;

        // Only arm once nothing else is on air (e.g. don't fire mid-crossfade).
        // The just-stopped cue is ignored: on a manual stop it may still be
        // fading out, and arming is only a pointer (no playback), so its tail
        // must not block the advance.
        audio::CueId stopped_cue;
        {
            auto it = item_uuid_to_cue_.find(stopped_uuid);
            if (it != item_uuid_to_cue_.end()) stopped_cue = it->second;
        }
        for (auto& [_, c] : cues_) {
            if (c.id == stopped_cue) continue;
            if (auto* pi = engine_.find_cue(c.id)) {
                const auto ts = pi->stats().transport;
                if (ts == audio::TransportState::Playing  ||
                    ts == audio::TransportState::FadingIn ||
                    ts == audio::TransportState::FadingOut||
                    ts == audio::TransportState::Paused) return;
            }
        }

        // Locate the stopped item and confirm it has no end behaviour.
        json* found = nullptr;
        std::vector<int> stopped_path;
        std::function<void(json&, std::vector<int>&)> walk;
        walk = [&](json& arr, std::vector<int>& path) {
            if (found || !arr.is_array()) return;
            for (std::size_t i = 0; i < arr.size(); ++i) {
                if (found) return;
                json& it = arr[i];
                if (!it.is_object()) continue;
                path.push_back(static_cast<int>(i));
                if (it.value("uuid", std::string{}) == stopped_uuid) {
                    found = &it; stopped_path = path; path.pop_back(); return;
                }
                if (it.value("type", std::string{}) == "group" &&
                    it.contains("children")) walk(it["children"], path);
                path.pop_back();
            }
        };
        if (document_.contains("items")) {
            std::vector<int> p;
            walk(document_["items"], p);
        }
        if (!found) return;
        // Only the "nothing" end behaviour is armed here — every other action
        // is auto-advanced by the sequencer itself.
        std::string action = "nothing";
        if (found->contains("endBehavior") && (*found)["endBehavior"].is_object())
            action = json_get_or((*found)["endBehavior"], "action",
                                 std::string{"nothing"});
        if (action != "nothing") return;

        // Advance to the next sibling in document order.
        std::vector<int> next_path = stopped_path;
        const json* show_tabs = tabs::tab_list(document_);
        if (show_tabs && stopped_path.size() == 1) {
            // A top-level cue in a tabbed show: its tab decides what follows.
            const auto next = tabs::next_in_tab(document_, stopped_uuid);
            next_to_arm = next.uuid;
            if (next_to_arm.empty() && !was_manual && next.at_end != "stop") {
                next_to_arm = tabs::first_playable_in_tab(document_, next.tab_id);
            }
        } else if (!next_path.empty()) {
            next_path.back()++;
            const std::string nxt = resolve_index_path_locked(next_path);
            if (!nxt.empty()) {
                next_to_arm = nxt;
            } else if (!was_manual) {
                // Fell off the end on a natural end → wrap to the first playable
                // item so a single GO restarts the show. A manual stop leaves
                // the arming empty (operator is holding the show). In a tabbed
                // show that means the first cue of this cue's own tab.
                if (show_tabs) {
                    const auto& root = document_["items"][static_cast<std::size_t>(stopped_path[0])];
                    const std::string tab = tabs::root_tab_id(root, *show_tabs);
                    std::string at_end;
                    for (const auto& t : *show_tabs) {
                        if (t.value("id", std::string{}) == tab) at_end = t.value("atEnd", std::string{});
                    }
                    if (at_end != "stop") next_to_arm = tabs::first_playable_in_tab(document_, tab);
                } else {
                    next_to_arm = first_playable_item_uuid_locked();
                }
            }
        }
    }

    if (!next_to_arm.empty()) set_next_item_override(next_to_arm, /*manual=*/false);
}

void ProjectState::arm_first_item_on_open() {
    std::string first;
    {
        std::lock_guard lock{mutex_};
        if (document_.contains("settings") && document_["settings"].is_object()) {
            const auto& s = document_["settings"];
            if (s.contains("autoCueNextWithoutEndBehavior") &&
                s["autoCueNextWithoutEndBehavior"].is_boolean() &&
                !s["autoCueNextWithoutEndBehavior"].get<bool>()) return;
        }
        if (!next_item_override_.empty()) return;  // already armed
        // Don't clobber a rejoined running session.
        for (auto& [_, c] : cues_) {
            if (auto* pi = engine_.find_cue(c.id)) {
                const auto ts = pi->stats().transport;
                if (ts != audio::TransportState::Stopped) return;
            }
        }
        first = first_playable_item_uuid_locked();
    }
    if (!first.empty()) set_next_item_override(first, /*manual=*/false);
}

void ProjectState::handle_item_ended(const SequencedItem& item) {
    // Ensure the engine explicitly transitions the transport state and 
    // triggers a cue_state broadcast so the client UI updates.
    engine_.stop(item.cue_id);

    // Restore ducked gains first so the next item starts with clean levels.
    ducks_.release(item.duck_token);

    // The Start Next marker already advanced the playlist while this cue was
    // still playing — firing the end behaviour now would trigger the next
    // item a second time.
    if (item.start_next_triggered) {
        Logger::playback("END BEHAVIOUR suppressed for '{}' "
                         "(Start Next marker already fired)", item.uuid);
        return;
    }

    // Wait before next (#8): the cue has ended, the advance waits its turn.
    if (item.advance_delay_sec > 0.0 &&
        (item.end_action == "next" || item.end_action == "goto-item" ||
         item.end_action == "goto-index")) {
        const auto wait = std::chrono::milliseconds{
            static_cast<long long>(item.advance_delay_sec * 1000.0)};
        {
            std::lock_guard slock{sequencer_mutex_};
            delayed_advances_.push_back({item, std::chrono::steady_clock::now() + wait});
        }
        Logger::playback("END BEHAVIOUR for '{}' waits {} ms", item.uuid, wait.count());
        broadcast_advance_pending(item.uuid, wait.count());
        return;
    }
    run_end_behaviour(item);
}

void ProjectState::fire_due_advances() {
    std::vector<SequencedItem> due;
    std::string still_waiting;
    long long   still_waiting_ms = 0;
    {
        std::lock_guard slock{sequencer_mutex_};
        if (delayed_advances_.empty()) return;
        const auto now = std::chrono::steady_clock::now();
        for (auto it = delayed_advances_.begin(); it != delayed_advances_.end();) {
            if (it->due <= now) { due.push_back(std::move(it->item)); it = delayed_advances_.erase(it); }
            else ++it;
        }
        if (due.empty()) return;
        if (!delayed_advances_.empty()) {
            const auto& next = delayed_advances_.front();
            still_waiting    = next.item.uuid;
            still_waiting_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   next.due - now).count();
        }
    }
    broadcast_advance_pending(still_waiting, still_waiting_ms);
    for (const auto& item : due) {
        try { run_end_behaviour(item); }
        catch (const std::exception& e) {
            Logger::error("delayed end behaviour for '{}' failed: {}", item.uuid, e.what());
        }
    }
}

void ProjectState::cancel_delayed_advances() {
    bool had = false;
    {
        std::lock_guard slock{sequencer_mutex_};
        had = !delayed_advances_.empty();
        delayed_advances_.clear();
    }
    if (had) broadcast_advance_pending({}, 0);
}

void ProjectState::broadcast_advance_pending(const std::string& from_uuid, long long due_in_ms) {
    std::function<void(const json&)> cb;
    {
        std::lock_guard lock{mutex_};
        cb = ui_state_broadcaster_;
    }
    if (cb) cb(json{{"type", "doc_patch"}, {"op", "advance_pending"},
                    {"fromUuid", from_uuid}, {"dueInMs", due_in_ms}});
}

void ProjectState::run_end_behaviour(const SequencedItem& item) {
    // Read end-behaviour from the document.
    std::string      end_action;
    std::string      target_uuid;
    std::vector<int> target_index;   // index *path* through the item tree
    {
        std::lock_guard lock{mutex_};
        json* found = nullptr;
        const std::string& uuid = item.uuid;
        std::function<void(json&)> walk;
        walk = [&](json& arr) {
            if (found || !arr.is_array()) return;
            for (auto& it : arr) {
                if (found) return;
                if (!it.is_object()) continue;
                if (it.value("uuid", std::string{}) == uuid) { found = &it; return; }
                if (it.value("type", std::string{}) == "group" &&
                    it.contains("children")) walk(it["children"]);
            }
        };
        json& doc = document_;
        if (doc.contains("items"))              walk(doc["items"]);
        if (!found && doc.contains("cartOnlyItems")) walk(doc["cartOnlyItems"]);

        if (found && found->contains("endBehavior") &&
            (*found)["endBehavior"].is_object()) {
            const auto& eb = (*found)["endBehavior"];
            end_action   = eb.value("action",      std::string{});
            target_uuid  = eb.value("targetUuid",  std::string{});
            // targetIndex is an index *path* (array of ints) — see the client's
            // findItemByIndex. Read it element-by-element: eb.value<int>(...)
            // would throw type_error.302 because the stored value is an array,
            // which previously propagated out of the sequencer thread and
            // crashed the server whenever an item carrying a targetIndex ended.
            if (eb.contains("targetIndex") && eb["targetIndex"].is_array()) {
                for (const auto& v : eb["targetIndex"]) {
                    if (v.is_number_integer()) target_index.push_back(v.get<int>());
                }
            }
        }
    }

    Logger::playback("END BEHAVIOUR: item '{}' action='{}' targetUuid='{}' targetIndexLen={}",
                     item.uuid, end_action, target_uuid, target_index.size());
    // What this starts is part of the same tab run, if there is one.
    RunTabScope run{item.run_tab};

    if (end_action == "loop") {
        // Normally a looping cue never reaches here (the audio thread seeks
        // back to the in-point on EOF). This is the fallback path for when the
        // engine couldn't loop (e.g. a decoder that can't seek) — re-trigger
        // the same item so "loop" still loops, just with a gap.
        play_item(item.uuid);
    } else if (end_action == "next") {
        std::string next_uuid;
        {
            std::lock_guard lock{mutex_};
            // User-set override wins; consume it.
            if (!next_item_override_.empty()) {
                next_uuid = std::move(next_item_override_);
                next_item_override_.clear(); next_item_override_manual_ = false;
            } else {
                next_uuid = resolve_next_item_locked(item.uuid);
            }
        }
        // Don't restart a next item that's already on air (the operator
        // started it manually, or a Start Next / crossfade beat us to it).
        if (!next_uuid.empty()) {
            if (item_on_air(next_uuid)) {
                Logger::playback("END BEHAVIOUR next: item '{}' already "
                                 "on air — not restarting", next_uuid);
            } else {
                trigger_item(next_uuid);
            }
        }
    } else if (end_action == "goto-item" && !target_uuid.empty()) {
        trigger_item(target_uuid);
    } else if (end_action == "goto-index" && !target_index.empty()) {
        std::string idx_uuid;
        {
            std::lock_guard lock{mutex_};
            idx_uuid = resolve_index_path_locked(target_index);
        }
        if (idx_uuid.empty()) {
            Logger::warn("END BEHAVIOUR goto-index: index path did not resolve "
                         "to any item (item '{}')", item.uuid);
        } else {
            trigger_item(idx_uuid);
        }
    } else {
        // "nothing" (or unrecognized) end behaviour: no auto-advance, but the
        // server may still arm the next item as "Up Next" so the operator can
        // step through the list with a single GO (#28). A natural end wraps to
        // the top of the playlist at the end of the list.
        arm_next_after_stop(item.uuid, /*was_manual=*/false);
    }
}

} // namespace liveplay::core
