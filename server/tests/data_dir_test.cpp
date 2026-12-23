// ============================================================================
// data_dir_test.cpp - an update must not delete the server's accounts.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
// ============================================================================
#include "liveplay/core/data_dir.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;
using namespace liveplay::core;

static int failures = 0;
static void check(const char* what, bool ok) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}
static void write(const fs::path& p, const std::string& body) {
    fs::create_directories(p.parent_path());
    std::ofstream{p, std::ios::binary} << body;
}
static std::string read(const fs::path& p) {
    std::ifstream f{p, std::ios::binary};
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

int main() {
    // ---- Which folders an update replaces ---------------------------------
    check("the desktop app's server folder (Windows, Linux)",
          is_replaced_by_updates("C:/Users/x/AppData/Local/Programs/liveplay/resources/server-bin"));
    check("the desktop app's server folder (macOS)",
          is_replaced_by_updates("/Applications/LivePlay.app/Contents/Resources/server-bin"));
    check("the same with a trailing separator",
          is_replaced_by_updates("/Applications/LivePlay.app/Contents/Resources/server-bin/"));
    check("LivePlay Server.app on macOS",
          is_replaced_by_updates("/Applications/LivePlay Server.app/Contents/MacOS"));
    check("not a self-built server", !is_replaced_by_updates("/home/x/liveplay/server/build"));
    check("not a portable copy", !is_replaced_by_updates("D:/Show/LivePlay Server"));
    check("not a folder that only happens to be called MacOS", !is_replaced_by_updates("/home/x/MacOS"));

    // ---- Moving an existing installation's files --------------------------
    const fs::path root = fs::temp_directory_path() / "liveplay-data-dir-test";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path from = root / "server-bin", to = root / "user";
    fs::create_directories(to);
    write(from / "users.json", "accounts");
    write(from / "secret.key", "key");
    write(from / "prefs" / "alice.json", "prefs");
    write(from / "liveplay-server", "binary");
    write(from / "outputs.json", "old outputs");
    write(to / "outputs.json", "current outputs");

    check("nothing fails to copy", carry_over_data(from, to).empty());
    check("accounts come across", read(to / "users.json") == "accounts");
    check("so does the key that opens sealed credentials", read(to / "secret.key") == "key");
    check("and each person's preferences", read(to / "prefs" / "alice.json") == "prefs");
    check("a file already there is kept", read(to / "outputs.json") == "current outputs");
    check("nothing else is copied", !fs::exists(to / "liveplay-server"));
    check("a file that never existed is not invented", !fs::exists(to / "liveplay.json"));

    write(to / "users.json", "edited since");
    carry_over_data(from, to);
    check("a second start does not bring the old accounts back", read(to / "users.json") == "edited since");

    fs::remove_all(root, ec);
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
