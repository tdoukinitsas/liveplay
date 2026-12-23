// ============================================================================
// liveplay/core/data_dir.hpp
// ----------------------------------------------------------------------------
// Where a packaged server may keep its files.
//
// Beside the executable is fine for a portable or self-built server. It is not
// for an installed one: the Windows installer removes the whole install folder
// before an update, and on macOS the new .app replaces the old. Up to 2.6.0
// that took users.json, outputs.json, prefs/ and secret.key with it, so an
// update dropped every account and output mapping, and left a server that had
// asked for a password open to anyone.
// ============================================================================
#pragma once

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace liveplay::core {

// True when `exe_dir` belongs to an install that an update replaces:
// resources/server-bin inside the desktop app (every platform), or the
// standalone LivePlay Server.app on macOS.
inline bool is_replaced_by_updates(const std::filesystem::path& exe_dir) {
    // "a/b/" has an empty filename; step past the trailing separator.
    const auto dir = exe_dir.has_filename() ? exe_dir : exe_dir.parent_path();
    if (dir.filename() == "server-bin") return true;
    return dir.filename() == "MacOS" && dir.parent_path().filename() == "Contents";
}

// Copy what a server kept in `from` to `to`, one time only: anything already in
// `to` is the copy being edited and is left alone. Returns the names that could
// not be copied.
//
// secret.key matters as much as the rest: every show this installation sealed
// depends on it, so moving without it strands their credentials (R2-20).
inline std::vector<std::string> carry_over_data(const std::filesystem::path& from,
                                                const std::filesystem::path& to) {
    namespace fs = std::filesystem;
    std::vector<std::string> failed;
    for (const char* name : {"liveplay.json", "users.json", "outputs.json", "secret.key", "prefs"}) {
        std::error_code ec;
        if (!fs::exists(from / name, ec) || fs::exists(to / name, ec)) continue;
        ec.clear();
        fs::copy(from / name, to / name, fs::copy_options::recursive, ec);
        if (ec) failed.emplace_back(std::string{name} + ": " + ec.message());
    }
    return failed;
}

} // namespace liveplay::core
