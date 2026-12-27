// Ducking with more than one ducker, and duckers that are stopped rather than
// left to end. Each case here left cues stuck at the duck level up to 2.6.0.
#include "liveplay/core/duck_ledger.hpp"

#include <cmath>
#include <cstdio>
#include <map>

using liveplay::audio::CueId;
using liveplay::core::DuckLedger;
using namespace std::chrono_literals;

static int failures = 0;
static void check(const char* what, bool ok) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}

struct Fake {
    std::map<std::string, float> level;
    int sets = 0;
    DuckLedger::Ramp last_ramp{0};
    DuckLedger ledger{
        [this](const CueId& c) -> std::optional<float> {
            const auto it = level.find(c.value);
            return it == level.end() ? std::nullopt : std::optional<float>{it->second};
        },
        [this](const CueId& c, float db, DuckLedger::Ramp ramp) {
            level[c.value] = db; ++sets; last_ramp = ramp;
        }};
    bool at(const char* cue, float db) { return std::abs(level.at(cue) - db) < 0.05f; }
};

int main() {
    const CueId bed{"bed"}, main_cue{"main"}, pad1{"pad1"}, pad2{"pad2"};
    const auto fresh = [] {
        Fake f;
        f.level = {{"bed", -6.0f}, {"main", 0.0f}, {"pad1", 0.0f}, {"pad2", -3.0f}};
        return f.level;
    };

    {   // One ducker.
        Fake f; f.level = fresh();
        const auto t = f.ledger.next_token();
        f.ledger.duck(t, bed, -20.0f, 250ms, 1000ms);
        check("one duck lowers the bed", f.at("bed", -20.0f) && f.last_ramp == 250ms);
        f.ledger.release(t);
        check("and its end brings it back over the release", f.at("bed", -6.0f) && f.last_ramp == 1000ms);
        f.ledger.release(t);
        check("a second release changes nothing", f.sets == 2);
    }
    {   // GO over a playing pad: the pad is stopped, not ended.
        Fake f; f.level = fresh();
        const auto t = f.ledger.next_token();
        f.ledger.duck(t, bed, -20.0f, 0ms, 0ms);
        f.ledger.duck(t, main_cue, -20.0f, 0ms, 0ms);
        f.ledger.release_all();
        check("stopping every ducker restores every cue", f.at("bed", -6.0f) && f.at("main", 0.0f));
        const auto t2 = f.ledger.next_token();
        f.ledger.duck(t2, main_cue, -20.0f, 0ms, 0ms);
        f.ledger.release(t2);
        check("and the next duck starts from the true level", f.at("main", 0.0f));
    }
    {   // Two overlapping pads, ending in either order.
        for (const bool first_ends_first : {true, false}) {
            Fake f; f.level = fresh();
            const auto t1 = f.ledger.next_token();
            f.ledger.duck(t1, bed,  -20.0f, 0ms, 0ms);
            f.ledger.duck(t1, pad2, -20.0f, 0ms, 0ms);
            const auto t2 = f.ledger.next_token();
            f.ledger.free(pad2);
            check("a pad fired over another plays at its own level", f.at("pad2", -3.0f));
            f.ledger.duck(t2, bed,  -10.0f, 0ms, 0ms);
            f.ledger.duck(t2, pad1, -10.0f, 0ms, 0ms);
            check("the deeper duck wins", f.at("bed", -20.0f));
            f.ledger.release(first_ends_first ? t1 : t2);
            check("the bed stays down while either plays", f.at("bed", first_ends_first ? -10.0f : -20.0f));
            check("and the pad still playing keeps its level", !first_ends_first || f.at("pad2", -3.0f));
            f.ledger.release(first_ends_first ? t2 : t1);
            check("then comes all the way back", f.at("bed", -6.0f) && f.at("pad1", 0.0f));
        }
    }
    {   // Pressing a playing pad again: new holds first, then the old ones go.
        Fake f; f.level = fresh();
        const auto t1 = f.ledger.next_token();
        f.ledger.duck(t1, bed, -20.0f, 0ms, 0ms);
        const auto t2 = f.ledger.next_token();
        f.ledger.duck(t2, bed, -20.0f, 0ms, 0ms);
        f.ledger.release(t1);
        check("a re-press neither pops nor re-ramps the bed", f.at("bed", -20.0f) && f.sets == 1);
        f.ledger.release(t2);
        check("and it still comes back", f.at("bed", -6.0f));
    }
    {   // A volume edit, or an autosave applying the document, mid-duck.
        Fake f; f.level = fresh();
        const auto t = f.ledger.next_token();
        f.ledger.duck(t, bed, -20.0f, 0ms, 0ms);
        f.ledger.set_own_level(bed, -6.0f, 50ms);
        check("applying the document doesn't lift a ducked cue", f.at("bed", -20.0f));
        f.ledger.set_own_level(bed, -12.0f, 50ms);
        check("own_level reports the level under the duck", f.ledger.own_level(bed) == -12.0f);
        f.ledger.release(t);
        check("a level set while ducked is the one it returns to", f.at("bed", -12.0f));
        check("a cue nobody holds has no such level", !f.ledger.own_level(bed));
        f.ledger.set_own_level(bed, -4.0f, 50ms);
        check("and is set directly", f.at("bed", -4.0f));
    }
    {   // A cue already quieter than the duck level.
        Fake f; f.level = fresh(); f.level["bed"] = -40.0f;
        const auto t = f.ledger.next_token();
        f.ledger.duck(t, bed, -20.0f, 0ms, 0ms);
        check("ducking never makes a cue louder", f.at("bed", -40.0f));
        f.ledger.release(t);
        check("nor does its release", f.at("bed", -40.0f));
    }
    {   // A cue deleted while it was held.
        Fake f; f.level = fresh();
        const auto t = f.ledger.next_token();
        f.ledger.duck(t, bed, -20.0f, 0ms, 0ms);
        f.level.erase("bed");
        f.ledger.release(t);
        check("a cue that has gone is left alone", f.level.count("bed") == 0 && !f.ledger.own_level(bed));
    }

    std::printf("%s\n", failures ? "FAILED" : "all checks pass");
    return failures ? 1 : 0;
}
