#pragma once
// ============================================================================
// remote_levels.hpp - the Remote pane's live faders, between the clients and
// the plugins that move them.
// ----------------------------------------------------------------------------
// Two threads, so neither a fader being dragged nor a desk that stopped
// answering ever holds up a WebSocket handler, a REST request or an event lane:
//
//   * The WRITER. A dragged fader sends a value per pointer move; set() only
//     records it and wakes the writer. While the writer is busy with one value
//     for a control, newer ones replace it: the latest value wins and nothing
//     queues up behind a slow device. Each value applied is broadcast, so every
//     other open Remote pane moves with the hand on the fader.
//
//   * The WATCHER. While at least one client has a Remote pane open (watch()),
//     it reads every level control a few times a second through its plugin
//     (Plugin::read_levels) and broadcasts what changed: a fader moved at the
//     desk moves in the pane. A connection that stops answering is reported
//     once per reason, and cleared when it answers again. Kinds without "feedback" show
//     what LivePlay last sent.
//
// Frames are doc_patch "remote_levels": { levels: { <controlId>: { db?, muted? } },
// offline: { <connectionId>: "why" }, acks: { <controlId>: { <client>: seq } } }.
// Only changed controls are listed; `offline` is the whole current set whenever
// it changes. `acks` names the last move of each client a write took in, so the
// pane a move came from can tell its own late echoes from news.
// ============================================================================
#include "liveplay/events/plugin.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace liveplay::core {

class RemoteLevels {
public:
    using json = nlohmann::json;

    // A level control, resolved against the show: its plugin, its
    // connection's config and what it points at.
    struct Ref {
        std::string          control_id;
        std::string          connection_id;
        events::Plugin*      plugin = nullptr;
        json                 connection = json::object();
        events::LevelTarget  target;
        bool                 feedback = false;   // the kind declares "feedback": true
        // The connection's own ceiling (the kind's "maxFrom"), when it has one.
        std::optional<double> max_db;
    };
    // One control, for a write; nullopt and `why` when it can't be moved.
    using ResolveOne = std::function<std::optional<Ref>(const std::string& control_id, std::string& why)>;
    // Every level control the pane can show right now (enabled, remote connections).
    using ResolveAll = std::function<std::vector<Ref>()>;
    using Broadcast  = std::function<void(const json& frame)>;

    RemoteLevels(ResolveOne one, ResolveAll all,
                 std::chrono::milliseconds poll = std::chrono::milliseconds{250});
    ~RemoteLevels();
    RemoteLevels(const RemoteLevels&) = delete;
    RemoteLevels& operator=(const RemoteLevels&) = delete;

    void set_broadcaster(Broadcast cb);

    // Move a control: `db`, `muted` or both. Returns at once. A `client` that
    // numbers its moves gets `seq` back in `acks` once this one is dealt with.
    void set(const std::string& control_id, std::optional<double> db, std::optional<bool> muted,
             const std::string& client = {}, std::int64_t seq = 0);

    // A client opened (true) or closed (false) a Remote pane. Counted; the
    // watcher runs while the count is above zero.
    void watch(bool on);

    // Everything known now, as a full "remote_levels" frame: what a pane that
    // has just opened shows until the next change.
    json snapshot() const;

    // The show changed: nothing known about the old one's controls is true of
    // the new one's.
    void forget();

    // Join both threads. Idempotent; the destructor calls it. Call it before
    // the plugins it uses are stopped.
    void stop();

private:
    struct Pending {
        std::optional<double> db;
        std::optional<bool>   muted;
        std::map<std::string, std::int64_t> acks;   // client → its latest move in here
    };
    struct Known {
        std::optional<double> db;
        std::optional<bool>   muted;
        // A hand moved it this recently: a read that left the desk before the
        // move arrived would put the fader back where it was.
        std::chrono::steady_clock::time_point written{};
    };

    void writer_loop();
    void watcher_loop();
    // Under mutex_: record `v` for `id`; true if that changed what is known.
    bool merge_locked(const std::string& id, const std::optional<double>& db,
                      const std::optional<bool>& muted, bool from_write);
    static json value_json(const Known& k);
    void emit(json frame);

    ResolveOne                one_;
    ResolveAll                all_;
    std::chrono::milliseconds poll_;

    mutable std::mutex                 mutex_;
    std::condition_variable            writer_cv_, watcher_cv_;
    std::map<std::string, Pending>     pending_;
    std::map<std::string, Known>       known_;
    std::map<std::string, std::string> offline_;   // connection id → why
    int                                watchers_ = 0;
    bool                               stop_ = false;
    Broadcast                          broadcast_;

    std::thread writer_, watcher_;
};

} // namespace liveplay::core
