// =============================================================================
// core/remote_levels.cpp - the Remote pane's live faders (see the header).
// =============================================================================
#include "liveplay/core/remote_levels.hpp"

#include "liveplay/logger.hpp"

#include <algorithm>
#include <cmath>
#include <set>

namespace liveplay::core {

using json = nlohmann::json;

namespace {
// A read taken this soon after a hand moved the fader may have left the desk
// before the move arrived; believing it would snap the fader back.
constexpr auto kEchoGuard = std::chrono::milliseconds{800};
// Below what any fader can show: a read that differs by less is not a move.
constexpr double kSameDb = 0.05;
} // namespace

RemoteLevels::RemoteLevels(ResolveOne one, ResolveAll all, std::chrono::milliseconds poll)
    : one_(std::move(one)), all_(std::move(all)), poll_(poll) {
    writer_  = std::thread([this] { writer_loop(); });
    watcher_ = std::thread([this] { watcher_loop(); });
}

RemoteLevels::~RemoteLevels() { stop(); }

void RemoteLevels::stop() {
    {
        std::lock_guard lock{mutex_};
        if (stop_ && !writer_.joinable() && !watcher_.joinable()) return;
        stop_ = true;
        broadcast_ = nullptr;
    }
    writer_cv_.notify_all();
    watcher_cv_.notify_all();
    if (writer_.joinable()) writer_.join();
    if (watcher_.joinable()) watcher_.join();
}

void RemoteLevels::set_broadcaster(Broadcast cb) {
    std::lock_guard lock{mutex_};
    broadcast_ = std::move(cb);
}

void RemoteLevels::set(const std::string& control_id, std::optional<double> db,
                       std::optional<bool> muted, const std::string& client, std::int64_t seq) {
    if (control_id.empty() || (!db && !muted)) return;
    if (db && !std::isfinite(*db)) return;
    {
        std::lock_guard lock{mutex_};
        if (stop_) return;
        auto& p = pending_[control_id];
        // Newer values replace older ones that haven't gone yet; a fader move
        // doesn't cancel a mute press that is still waiting, or the reverse.
        if (db) p.db = db;
        if (muted) p.muted = muted;
        if (!client.empty()) p.acks[client] = seq;
    }
    writer_cv_.notify_one();
}

void RemoteLevels::watch(bool on) {
    {
        std::lock_guard lock{mutex_};
        watchers_ = on ? watchers_ + 1 : std::max(0, watchers_ - 1);
    }
    watcher_cv_.notify_all();
}

json RemoteLevels::value_json(const Known& k) {
    json v = json::object();
    if (k.db) v["db"] = std::round(*k.db * 100.0) / 100.0;
    if (k.muted) v["muted"] = *k.muted;
    return v;
}

json RemoteLevels::snapshot() const {
    std::lock_guard lock{mutex_};
    json levels = json::object();
    for (const auto& [id, k] : known_) levels[id] = value_json(k);
    json offline = json::object();
    for (const auto& [id, why] : offline_) offline[id] = why;
    return json{{"type", "doc_patch"}, {"op", "remote_levels"}, {"full", true},
                {"levels", std::move(levels)}, {"offline", std::move(offline)}};
}

void RemoteLevels::forget() {
    std::lock_guard lock{mutex_};
    pending_.clear();
    known_.clear();
    offline_.clear();
}

bool RemoteLevels::merge_locked(const std::string& id, const std::optional<double>& db,
                                const std::optional<bool>& muted, bool from_write) {
    auto& k = known_[id];
    const auto now = std::chrono::steady_clock::now();
    if (!from_write && now - k.written < kEchoGuard) return false;
    bool changed = false;
    if (db && (!k.db || std::abs(*k.db - *db) >= kSameDb)) { k.db = db; changed = true; }
    if (muted && k.muted != muted) { k.muted = muted; changed = true; }
    if (from_write) k.written = now;
    return changed;
}

void RemoteLevels::emit(json frame) {
    Broadcast cb;
    {
        std::lock_guard lock{mutex_};
        cb = broadcast_;
    }
    if (!cb) return;
    frame["type"] = "doc_patch";
    frame["op"]   = "remote_levels";
    try { cb(frame); }
    catch (const std::exception& e) { Logger::warn("Remote: broadcast failed: {}", e.what()); }
}

void RemoteLevels::writer_loop() {
    for (;;) {
        std::map<std::string, Pending> batch;
        {
            std::unique_lock lock{mutex_};
            writer_cv_.wait(lock, [&] { return stop_ || !pending_.empty(); });
            if (stop_) return;
            batch.swap(pending_);
        }
        json levels = json::object(), failed = json::object(), acks = json::object();
        for (auto& [id, p] : batch) {
            std::string why;
            const auto ref = one_(id, why);
            events::Result r;
            if (!ref || !ref->plugin) {
                r = events::Result::fail(why.empty() ? "this control can't be moved" : why);
            } else {
                // What the device will be given is what the panes are told.
                if (p.db && ref->max_db) p.db = std::min(*p.db, *ref->max_db);
                try { r = ref->plugin->set_level(ref->connection, ref->target, p.db, p.muted); }
                catch (const std::exception& e) { r = events::Result::fail(e.what()); }
            }
            if (!p.acks.empty()) acks[id] = p.acks;
            std::lock_guard lock{mutex_};
            if (!r.ok) {
                Logger::debug("Remote: '{}' not moved: {}", id, r.error);
                failed[id] = r.error;
                // Back to where it is, on the pane that moved it.
                if (const auto k = known_.find(id); k != known_.end()) levels[id] = value_json(k->second);
                continue;
            }
            merge_locked(id, p.db, p.muted, /*from_write=*/true);
            levels[id] = value_json(known_[id]);
        }
        if (!levels.empty() || !failed.empty()) {
            json frame{{"levels", std::move(levels)}};
            if (!failed.empty()) frame["failed"] = std::move(failed);
            if (!acks.empty()) frame["acks"] = std::move(acks);
            emit(std::move(frame));
        }
    }
}

void RemoteLevels::watcher_loop() {
    for (;;) {
        {
            std::unique_lock lock{mutex_};
            watcher_cv_.wait(lock, [&] { return stop_ || watchers_ > 0; });
            if (stop_) return;
        }

        std::vector<Ref> refs;
        try { refs = all_(); }
        catch (const std::exception& e) { Logger::warn("Remote: listing levels failed: {}", e.what()); }

        // One read per connection: a mixer answers a burst of gets far faster
        // than the same number one at a time.
        std::map<std::string, std::vector<const Ref*>> by_connection;
        for (const auto& r : refs)
            if (r.feedback && r.plugin) by_connection[r.connection_id].push_back(&r);

        json levels = json::object();
        std::map<std::string, std::string> offline_now;
        for (const auto& [connection_id, group] : by_connection) {
            std::vector<events::LevelTarget> targets;
            for (const auto* r : group) targets.push_back(r->target);
            events::LevelsRead read;
            try { read = group.front()->plugin->read_levels(group.front()->connection, targets); }
            catch (const std::exception& e) { read.error = e.what(); }
            if (!read.error.empty()) {
                offline_now[connection_id] = read.error;
                continue;
            }
            std::lock_guard lock{mutex_};
            for (std::size_t i = 0; i < group.size() && i < read.values.size(); ++i) {
                const auto& v = read.values[i];
                if (!v.db && !v.muted) continue;
                const auto& id = group[i]->control_id;
                if (merge_locked(id, v.db, v.muted, /*from_write=*/false))
                    levels[id] = value_json(known_[id]);
            }
        }

        json frame = json::object();
        {
            std::lock_guard lock{mutex_};
            if (offline_now != offline_) {
                // Once when it goes, and again when the reason changes.
                for (const auto& [id, why] : offline_now) {
                    const auto was = offline_.find(id);
                    if (was == offline_.end() || was->second != why)
                        Logger::warn("Remote: connection '{}' is offline: {}", id, why);
                }
                offline_ = offline_now;
                json off = json::object();
                for (const auto& [id, why] : offline_) off[id] = why;
                frame["offline"] = std::move(off);
            }
        }
        if (!levels.empty()) frame["levels"] = std::move(levels);
        if (!frame.empty()) emit(std::move(frame));

        std::unique_lock lock{mutex_};
        watcher_cv_.wait_for(lock, poll_, [&] { return stop_; });
        if (stop_) return;
    }
}

} // namespace liveplay::core
