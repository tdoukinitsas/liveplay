#pragma once
// Who is holding which cue down.
//
// A cue with `duck-others` lowers every other cue while it plays. Each ducker
// used to remember the levels it found and put them back when it ended, which
// only works for one at a time. The second of two overlapping ones found the
// levels the first had already lowered and "restored" those, and one that was
// stopped rather than ended never restored anything: press GO over a cart pad
// and the main cue, and every cue after it, played at the pad's duck level.
//
// So the levels live here instead, once per cue: its own level, and a hold for
// each ducker on it. The cue plays at the lowest of them, and goes back to its
// own level when the last hold is released, whatever order they end in.
#include "liveplay/audio/types.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace liveplay::core {

class DuckLedger {
public:
    using Token  = std::uint64_t;   // one play of one ducker; 0 is none
    using Ramp   = std::chrono::milliseconds;
    // A cue's level target now, or nullopt once it has left the engine.
    using Reader = std::function<std::optional<float>(const audio::CueId&)>;
    using Setter = std::function<void(const audio::CueId&, float db, Ramp)>;

    // Both run under the ledger's own lock, so two threads can't apply their
    // changes in the wrong order. They must not call back into it.
    DuckLedger(Reader read, Setter set) : read_(std::move(read)), set_(std::move(set)) {}

    Token next_token() {
        std::lock_guard lock{mutex_};
        return ++last_token_;
    }

    void duck(Token by, const audio::CueId& cue, float level_db, Ramp attack, Ramp release) {
        std::lock_guard lock{mutex_};
        const auto now = read_(cue);
        if (!now) return;
        auto& held = held_[cue.value];
        if (held.holds.empty()) held.own_db = *now;
        held.holds.push_back({by, level_db, release});
        settle(cue, held, attack);
    }

    // This ducker has ended, been stopped or moved on. Safe to repeat.
    void release(Token by) {
        if (by == 0) return;
        std::lock_guard lock{mutex_};
        for (auto it = held_.begin(); it != held_.end();) {
            auto& holds = it->second.holds;
            const auto hold = std::find_if(holds.begin(), holds.end(),
                                           [&](const Hold& h) { return h.by == by; });
            if (hold == holds.end()) { ++it; continue; }
            const Ramp ramp = hold->release;
            holds.erase(hold);
            settle(audio::CueId{it->first}, it->second, ramp);
            it = holds.empty() ? held_.erase(it) : std::next(it);
        }
    }

    // Every ducker has been stopped.
    void release_all() {
        std::lock_guard lock{mutex_};
        for (auto& [id, held] : held_) {
            const Ramp ramp = held.holds.back().release;
            held.holds.clear();
            settle(audio::CueId{id}, held, ramp);
        }
        held_.clear();
    }

    // This cue is starting as a ducker itself: it is the one to hear, so
    // whoever was playing before it no longer holds it down.
    void free(const audio::CueId& cue) {
        std::lock_guard lock{mutex_};
        const auto it = held_.find(cue.value);
        if (it == held_.end()) return;
        const Ramp ramp = it->second.holds.back().release;
        it->second.holds.clear();
        settle(cue, it->second, ramp);
        held_.erase(it);
    }

    // The cue's own level changed: a volume edit, a fade event, the show's
    // document applied again. Heard now, or when the last hold is released.
    void set_own_level(const audio::CueId& cue, float db, Ramp ramp) {
        std::lock_guard lock{mutex_};
        const auto it = held_.find(cue.value);
        if (it == held_.end()) { set_(cue, db, ramp); return; }
        it->second.own_db = db;
        settle(cue, it->second, ramp);
    }

    // The own level of a cue that is held down; nullopt when it isn't.
    std::optional<float> own_level(const audio::CueId& cue) const {
        std::lock_guard lock{mutex_};
        const auto it = held_.find(cue.value);
        return it == held_.end() ? std::nullopt : std::optional<float>{it->second.own_db};
    }

private:
    struct Hold { Token by; float level_db; Ramp release; };
    struct Held { float own_db = 0.0f; std::vector<Hold> holds; };

    void settle(const audio::CueId& cue, const Held& held, Ramp ramp) {
        const auto now = read_(cue);
        if (!now) return;
        float to = held.own_db;
        for (const auto& h : held.holds) to = std::min(to, h.level_db);
        // Already there, or on the way: a new ramp would restart that one.
        if (std::abs(to - *now) > 0.01f) set_(cue, to, ramp);
    }

    Reader read_;
    Setter set_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Held> held_;
    Token last_token_ = 0;
};

} // namespace liveplay::core
