// ============================================================================
// remote_controls_test.cpp - standalone assertions for the Remote pane layout.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed. What is pinned: every control a client gets back can be
// drawn on the raster, cleaning twice changes nothing, and a credential typed
// into a step never reaches the layout.
// ============================================================================
#include "liveplay/core/remote_controls.hpp"

#include <cstdio>
#include <string>

using namespace liveplay::core::remote;
using nlohmann::json;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what,
                detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

int main() {
    // ---- Nothing, or not a layout -------------------------------------------
    check("no layout is an empty one", clean(json()) == empty_layout());
    check("a non-object is an empty one", clean(json::array({1, 2})) == empty_layout());
    check("the default raster is 4 wide", empty_layout()["columns"] == kDefaultColumns);
    check("columns are clamped low", clean(json{{"columns", 0}})["columns"] == kMinColumns);
    check("columns are clamped high", clean(json{{"columns", 99}})["columns"] == kMaxColumns);
    check("a non-numeric column count is the default", clean(json{{"columns", "six"}})["columns"] == kDefaultColumns);

    // ---- Placement ----------------------------------------------------------
    json in{{"columns", 4}, {"controls", json::array({
        {{"id", "a"}, {"kind", "label"}, {"x", 3}, {"y", 0}, {"w", 2}, {"h", 1}},
        {{"id", "b"}, {"kind", "label"}, {"x", -5}, {"y", -1}, {"w", 0}, {"h", 0}},
        {{"id", "c"}, {"kind", "label"}, {"x", 1.6}, {"y", 200}, {"w", 40}, {"h", 40}},
    })}};
    json out = clean(in);
    const auto& a = out["controls"][0];
    const auto& b = out["controls"][1];
    const auto& c = out["controls"][2];
    check("a control hanging off the right edge is moved in", a["x"] == 2 && a["w"] == 2, a.dump());
    check("negative positions and empty sizes become the first cell", b["x"] == 0 && b["y"] == 0 &&
          b["w"] == 1 && b["h"] == 1, b.dump());
    check("a control wider than the raster is as wide as it", c["w"] == 4 && c["x"] == 0, c.dump());
    check("a control taller than a span is cut to one", c["h"] == kMaxRowSpan, c.dump());
    check("…and stays inside the rows", c["y"].get<int>() + c["h"].get<int>() <= kMaxRows, c.dump());

    // ---- What is kept --------------------------------------------------------
    in = json{{"controls", json::array({
        {{"id", "go"}, {"kind", "action"}, {"label", "Go"}, {"color", "#A0b1C2"}, {"icon", "play_arrow"},
         {"steps", json::array({
             {{"connectionId", "x"}, {"action", "mute"}, {"options", {{"strip", "ch/01"}}}},
             {{"connectionId", "x"}, {"presetId", "p"}},
             {{"connectionId", ""}, {"action", "mute"}},
             {{"connectionId", "x"}},
             "not a step",
             {{"connectionId", "h"}, {"action", "request"},
              {"options", {{"path", "/"}, {"headers", "Authorization: Bearer secret"}}}},
         })}},
        {{"id", "v"}, {"kind", "level"}, {"connectionId", "x"}, {"level", "fader"},
         {"options", {{"strip", "lr"}, {"headers", "X-Key: secret"}}}, {"steps", json::array()}},
        {{"id", "go"}, {"kind", "label"}},
        {{"id", ""}, {"kind", "label"}},
        {{"id", "s"}, {"kind", "slider"}},
        {{"id", "bad"}, {"kind", "label"}, {"color", "red"}, {"icon", "x"}},
        {{"id", "ic"}, {"kind", "action"}, {"icon", "Bad Icon!"}},
        "nonsense",
    })}};
    out = clean(in);
    const auto& list = out["controls"];
    check("duplicate, empty and unknown controls are dropped", list.size() == 4, list.dump());
    const json* go = find_control(out, "go");
    check("an action keeps its colour and icon", go && (*go)["color"] == "#A0b1C2" && (*go)["icon"] == "play_arrow");
    check("only steps with somewhere to go and something to do are kept", go && (*go)["steps"].size() == 3,
          go ? (*go)["steps"].dump() : "");
    check("a preset step keeps its preset", go && (*go)["steps"][1]["presetId"] == "p");
    check("a step's headers are never kept", out.dump().find("secret") == std::string::npos, out.dump());
    const json* v = find_control(out, "v");
    check("a fader keeps its target", v && (*v)["level"] == "fader" && (*v)["options"]["strip"] == "lr" &&
          !v->contains("steps"), v ? v->dump() : "");
    const json* bad = find_control(out, "bad");
    check("a colour that isn't #rrggbb is dropped", bad && !bad->contains("color"));
    check("a label has no icon", bad && !bad->contains("icon"));
    const json* ic = find_control(out, "ic");
    check("an icon that isn't a symbol name is dropped", ic && !ic->contains("icon") && (*ic)["steps"].empty());
    check("find_control misses cleanly", find_control(out, "nope") == nullptr &&
          find_control(json(), "go") == nullptr);

    // ---- Labels and limits ---------------------------------------------------
    std::string long_label;
    for (int i = 0; i < 40; ++i) long_label += "\xC3\xA4";   // ä, two bytes each
    out = clean(json{{"controls", json::array({{{"id", "l"}, {"kind", "label"}, {"label", long_label}}})}});
    const std::string kept = out["controls"][0]["label"];
    check("a long label is cut", kept.size() <= static_cast<std::size_t>(kMaxLabelBytes), std::to_string(kept.size()));
    check("…on a character boundary", kept.size() % 2 == 0, std::to_string(kept.size()));

    json many{{"controls", json::array()}};
    for (int i = 0; i < kMaxControls + 10; ++i)
        many["controls"].push_back({{"id", "c" + std::to_string(i)}, {"kind", "label"}});
    check("no more than the most controls", clean(many)["controls"].size() == static_cast<std::size_t>(kMaxControls));

    json steps{{"controls", json::array({{{"id", "s"}, {"kind", "action"}, {"steps", json::array()}}})}};
    for (int i = 0; i < kMaxSteps + 5; ++i)
        steps["controls"][0]["steps"].push_back({{"connectionId", "x"}, {"action", "mute"}});
    check("no more than the most steps", clean(steps)["controls"][0]["steps"].size() == static_cast<std::size_t>(kMaxSteps));

    // ---- Idempotent ----------------------------------------------------------
    const json once = clean(in);
    check("cleaning twice changes nothing", clean(once) == once);
    check("limits name the raster", limits()["maxColumns"] == kMaxColumns && limits()["maxRows"] == kMaxRows);

    std::printf(failures ? "\n%d check(s) failed\n" : "\nAll checks passed\n", failures);
    return failures ? 1 : 0;
}
