#pragma once
// ============================================================================
// remote_controls.hpp - the Remote pane's layout in a show document.
// ----------------------------------------------------------------------------
// The Remote pane is a grid of controls an operator lays out once per show and
// plays from a phone, a tablet or the desk: buttons that fire actions on the
// show's connections ("action carts"), live faders for a level on a mixer, and
// labels to group them. It lives at the document root as
//
//   "remote": {
//     "columns": 4,                       // the raster's width, in cells
//     "controls": [
//       { "id", "kind": "action" | "level" | "label",
//         "label", "color"?: "#rrggbb", "icon"?: "<material symbol>",
//         "x", "y", "w", "h",             // cells: position and span
//         // action: fired in order when pressed
//         "steps": [{ "connectionId", "action", "presetId"?, "options" }],
//         // level: a live level the connection's plugin declares ("levels")
//         "connectionId", "level", "options" }
//     ]
//   }
//
// The plugin of a step or level is always its connection's: a control never
// names one, so it can't disagree with where it goes. Only connections marked
// `remote` serve the pane (the toggle in Settings > Connections).
//
// Controls snap to the raster: whole cells, inside the columns. Overlaps are
// the editor's to resolve; this only keeps every value in range, so a client,
// a script or a hand-edited file can't hand the pane something it can't draw.
//
// A step's options never keep `headers`: an HTTP credential belongs on its
// connection or a preset, where LivePlay seals it on disk and never sends it
// to a client. A control would be a copy of it outside that protection.
// ============================================================================
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <string>

namespace liveplay::core::remote {

using json = nlohmann::json;

inline constexpr int         kMinColumns     = 2;
inline constexpr int         kMaxColumns     = 12;
inline constexpr int         kDefaultColumns = 4;
inline constexpr int         kMaxRows        = 64;    // y + h never passes this
inline constexpr int         kMaxRowSpan     = 8;
inline constexpr int         kMaxControls    = 256;
inline constexpr int         kMaxSteps       = 16;
inline constexpr std::size_t kMaxLabelBytes  = 64;
inline constexpr std::size_t kMaxIdBytes     = 64;

/** What a show without a Remote layout has. */
inline json empty_layout() {
    return json{{"columns", kDefaultColumns}, {"controls", json::array()}};
}

/** The limits, for clients (they draw the editor from them). */
inline json limits() {
    return json{{"minColumns", kMinColumns}, {"maxColumns", kMaxColumns},
                {"maxRows", kMaxRows}, {"maxRowSpan", kMaxRowSpan},
                {"maxControls", kMaxControls}, {"maxSteps", kMaxSteps},
                {"maxLabelBytes", kMaxLabelBytes}};
}

namespace detail {

inline std::string str(const json& o, const char* key) {
    const auto it = o.find(key);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

// At most `max` bytes, cut on a character boundary.
inline std::string cut_utf8(std::string s, std::size_t max) {
    if (s.size() <= max) return s;
    std::size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    s.resize(n);
    return s;
}

inline int integer(const json& o, const char* key, int def) {
    const auto it = o.find(key);
    if (it == o.end() || !it->is_number()) return def;
    const double v = it->get<double>();
    if (!std::isfinite(v)) return def;
    return static_cast<int>(std::lround(std::clamp(v, -1e6, 1e6)));
}

inline bool is_color(const std::string& s) {
    if (s.size() != 7 || s[0] != '#') return false;
    return std::all_of(s.begin() + 1, s.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
}

// A Material Symbols ligature name: lower-case letters, digits and '_'.
inline bool is_icon(const std::string& s) {
    if (s.empty() || s.size() > 40) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

inline json options_without_secrets(const json& o) {
    json out = o.is_object() ? o : json::object();
    out.erase("headers");
    return out;
}

} // namespace detail

/**
 * Every value in range, every control drawable; unknown kinds and malformed
 * entries are dropped, duplicate ids keep the first. Idempotent.
 */
inline json clean(const json& in) {
    using namespace detail;
    json out = empty_layout();
    if (!in.is_object()) return out;
    const int columns = std::clamp(integer(in, "columns", kDefaultColumns), kMinColumns, kMaxColumns);
    out["columns"] = columns;

    const auto list = in.find("controls");
    if (list == in.end() || !list->is_array()) return out;
    std::set<std::string> seen;
    for (const auto& c : *list) {
        if (static_cast<int>(out["controls"].size()) >= kMaxControls) break;
        if (!c.is_object()) continue;
        const std::string id = str(c, "id"), kind = str(c, "kind");
        if (id.empty() || id.size() > kMaxIdBytes || !seen.insert(id).second) continue;
        if (kind != "action" && kind != "level" && kind != "label") continue;

        const int w = std::clamp(integer(c, "w", 1), 1, columns);
        const int h = std::clamp(integer(c, "h", 1), 1, kMaxRowSpan);
        json e{
            {"id", id}, {"kind", kind},
            {"label", cut_utf8(str(c, "label"), kMaxLabelBytes)},
            {"x", std::clamp(integer(c, "x", 0), 0, columns - w)},
            {"y", std::clamp(integer(c, "y", 0), 0, kMaxRows - h)},
            {"w", w}, {"h", h},
        };
        if (const auto color = str(c, "color"); is_color(color)) e["color"] = color;

        if (kind == "action") {
            if (const auto icon = str(c, "icon"); is_icon(icon)) e["icon"] = icon;
            json steps = json::array();
            if (const auto s = c.find("steps"); s != c.end() && s->is_array()) {
                for (const auto& step : *s) {
                    if (static_cast<int>(steps.size()) >= kMaxSteps) break;
                    if (!step.is_object()) continue;
                    const std::string conn = str(step, "connectionId"), action = str(step, "action"),
                                      preset = str(step, "presetId");
                    if (conn.empty() || (action.empty() && preset.empty())) continue;
                    json one{{"connectionId", conn}, {"action", action},
                             {"options", options_without_secrets(step.value("options", json::object()))}};
                    if (!preset.empty()) one["presetId"] = preset;
                    steps.push_back(std::move(one));
                }
            }
            e["steps"] = std::move(steps);
        } else if (kind == "level") {
            e["connectionId"] = str(c, "connectionId");
            e["level"]        = str(c, "level");
            e["options"]      = options_without_secrets(c.value("options", json::object()));
        }
        out["controls"].push_back(std::move(e));
    }
    return out;
}

/** The control with this id, or nullptr. */
inline const json* find_control(const json& layout, const std::string& id) {
    if (!layout.is_object()) return nullptr;
    const auto list = layout.find("controls");
    if (list == layout.end() || !list->is_array()) return nullptr;
    for (const auto& c : *list)
        if (c.is_object() && detail::str(c, "id") == id) return &c;
    return nullptr;
}

} // namespace liveplay::core::remote
