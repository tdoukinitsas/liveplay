// ============================================================================
// main.cpp — LivePlay server entrypoint
// ----------------------------------------------------------------------------
// Milestone 1 deliverable: bring the binary up, print the startup banner, run
// the colour-coded logger through its paces, and idle on a clean shutdown
// signal. The audio engine (Milestone 2) and networking layer (Milestone 3)
// plug in at the marked extension points.
// ============================================================================
#include "liveplay/audio/engine.hpp"
#include "liveplay/core/backup_manager.hpp"
#include "liveplay/core/data_dir.hpp"
#include "liveplay/core/project_state.hpp"
#include "liveplay/core/server_config.hpp"
#include "liveplay/core/user_prefs.hpp"
#include "liveplay/core/user_store.hpp"
#include "liveplay/core/secrets.hpp"
#include "liveplay/crash_handler.hpp"
#include "liveplay/logger.hpp"
#include "liveplay/util/unicode_path.hpp"
#include "liveplay/net/control_server.hpp"
#include "liveplay/net/discovery.hpp"
#include "liveplay/tray.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <map>
#include <string_view>
#include <thread>

#if defined(_WIN32)
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <iphlpapi.h>
    #include <windows.h>
    #pragma comment(lib, "iphlpapi.lib")
    #pragma comment(lib, "ws2_32.lib")
#else
    #include <arpa/inet.h>
    #include <ifaddrs.h>
    #include <net/if.h>        // IFF_UP, IFF_LOOPBACK (macOS/BSD don't expose
                               // these via <sys/socket.h> the way Linux does)
    #include <netdb.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <sys/types.h>
    #include <unistd.h>
#  if defined(__APPLE__)
#    include <mach-o/dyld.h>   // _NSGetExecutablePath
#  endif
#endif

#ifndef LIVEPLAY_SERVER_VERSION
#define LIVEPLAY_SERVER_VERSION "0.0.0"
#endif
#ifndef LIVEPLAY_SERVER_NAME
#define LIVEPLAY_SERVER_NAME "liveplay-server"
#endif

namespace {

namespace audio = liveplay::audio;
namespace core  = liveplay::core;
namespace net   = liveplay::net;
using liveplay::Logger;

// Default control-surface port. Overridable via --port or LIVEPLAY_PORT.
constexpr int kDefaultPort = 4480;

// Global "keep running" flag, flipped by the signal handler.
std::atomic<bool> g_running{true};

extern "C" void handle_signal(int sig) {
    // Stay async-signal-safe: only touch the atomic, defer the actual logging.
    (void)sig;
    g_running.store(false);
}

#if defined(_WIN32)
// Handle CTRL_CLOSE_EVENT (user closes the console window) and CTRL_BREAK_EVENT
// gracefully. Without this handler Windows hard-kills the process after 5 s with
// no crash log and no auto-restart — the same symptom the user sees as "server
// crashed with no logs". Must use WINAPI (__stdcall) calling convention.
static BOOL WINAPI console_ctrl_handler(DWORD type) {
    if (type == CTRL_CLOSE_EVENT || type == CTRL_BREAK_EVENT) {
        g_running.store(false);
        // Sleep just under Windows' 5-second kill window so the main loop has
        // time to complete the clean-shutdown sequence before we return.
        std::this_thread::sleep_for(std::chrono::milliseconds(4500));
        return TRUE;
    }
    return FALSE; // pass CTRL_C through to the default SIGINT handler
}
#endif

void install_signal_handlers() {
    std::signal(SIGINT,  handle_signal);
    std::signal(SIGTERM, handle_signal);
#if defined(SIGHUP)
    std::signal(SIGHUP,  handle_signal);
#endif
#if defined(SIGPIPE)
    // Ignore SIGPIPE so that writing to a closed socket returns EPIPE instead
    // of killing the process.  Without this, the broadcast thread can be
    // terminated silently (no crash handler, no restart) the moment a client
    // disconnects while a write is in-flight — particularly likely on loopback
    // where the TCP teardown and new-connection handshake arrive almost
    // simultaneously.
    std::signal(SIGPIPE, SIG_IGN);
#endif
#if defined(_WIN32)
    SetConsoleCtrlHandler(&console_ctrl_handler, TRUE);
#endif
}

// Best-effort discovery of a routable IPv4 address. Falls back to 127.0.0.1
// when nothing better is available (e.g. machines with only loopback).
std::string discover_local_ipv4() {
#if defined(_WIN32)
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return "127.0.0.1";

    ULONG buf_len = 15000;
    std::string buffer;
    buffer.resize(buf_len);
    auto* addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
    DWORD rv = GetAdaptersAddresses(AF_INET,
                                    GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                        GAA_FLAG_SKIP_DNS_SERVER,
                                    nullptr, addrs, &buf_len);
    std::string result = "127.0.0.1";
    if (rv == NO_ERROR) {
        for (auto* a = addrs; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                auto* sa = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
                char buf[INET_ADDRSTRLEN] = {0};
                if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) {
                    result = buf;
                    break;
                }
            }
            if (result != "127.0.0.1") break;
        }
    }
    WSACleanup();
    return result;
#else
    struct ifaddrs* ifap = nullptr;
    if (getifaddrs(&ifap) != 0 || !ifap) return "127.0.0.1";
    std::string result = "127.0.0.1";
    for (auto* ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        char buf[INET_ADDRSTRLEN] = {0};
        auto* sa = reinterpret_cast<sockaddr_in*>(ifa->ifa_addr);
        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) {
            result = buf;
            break;
        }
    }
    freeifaddrs(ifap);
    return result;
#endif
}

const char* platform_tag() {
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#elif defined(__linux__)
    return "Linux";
#else
    return "Unknown";
#endif
}

// Compose-and-print the startup banner. The logger lets us push raw ANSI lines
// straight through; we just build the strings here.
void print_banner(const std::string& bind_iface, int port) {
    using namespace liveplay;

    constexpr std::string_view C_RESET = "\033[0m";
    constexpr std::string_view C_BOLD  = "\033[1m";
    constexpr std::string_view C_DIM   = "\033[2m";
    constexpr std::string_view C_RED   = "\033[31m";
    constexpr std::string_view C_GREEN = "\033[32m";
    constexpr std::string_view C_YEL   = "\033[33m";

    // Compact helper: wrap a literal in an ANSI colour and reset.
    auto clr = [](std::string_view code, std::string_view text) {
        return std::string{code} + std::string{text} + "\033[0m";
    };

    // ASCII-art play-button-in-circle — same design language as the SVG icon.
    Logger::raw("");
    Logger::raw(std::string{C_RESET} + "  ▶" + std::string{C_RED} + "⬤" + std::string{C_RESET});
    Logger::raw("");

    Logger::raw(std::string{C_BOLD} + "  LivePlay Server " + std::string{C_RESET} +
                std::string{C_DIM} + "v" + LIVEPLAY_SERVER_VERSION + std::string{C_RESET} +
                std::string{C_DIM} + "  (" + platform_tag() + ")" + std::string{C_RESET});
    Logger::raw(std::string{C_DIM} +
                "  Open-source audio playback engine for live sound operators" +
                std::string{C_RESET});
    Logger::raw("");
    Logger::raw(std::string{C_DIM} + "  Repository  " + std::string{C_RESET} +
                "https://github.com/tdoukinitsas/liveplay");
    Logger::raw(std::string{C_DIM} + "  License     " + std::string{C_RESET} +
                "AGPL-3.0-only");
    Logger::raw(std::string{C_DIM} + "  Authors     " + std::string{C_RESET} +
                "Thomas Doukinitsas & LivePlay contributors");
    Logger::raw("");
    Logger::rule();
    Logger::raw("");

    // Connection instructions block.
    const std::string lan_ip = discover_local_ipv4();
    Logger::raw(std::string{C_GREEN} + std::string{C_BOLD} +
                "  Listening" + std::string{C_RESET});
    Logger::raw("    REST       " + std::string{C_BOLD} + "http://" +
                bind_iface + ":" + std::to_string(port) + std::string{C_RESET});
    Logger::raw("    WebSocket  " + std::string{C_BOLD} + "ws://" +
                bind_iface + ":" + std::to_string(port) + "/ws" + std::string{C_RESET});
    Logger::raw("    LAN reach  " + std::string{C_BOLD} + "http://" + lan_ip +
                ":" + std::to_string(port) + std::string{C_RESET});
    Logger::raw("");
    Logger::raw(std::string{C_RED} + std::string{C_BOLD} +
                "  Connect a LivePlay client" + std::string{C_RESET});
    Logger::raw(std::string{C_RESET} +
                "    1) Launch the LivePlay desktop client on this network." +
                std::string{C_RESET});
    Logger::raw(std::string{C_RESET} +
                "    2) On the welcome screen, select Remote and either use auto discovery or enter the Server Address:" +
                std::string{C_RED});
    Logger::raw("       " + std::string{C_BOLD} + lan_ip + ":" +
                std::to_string(port) + std::string{C_RESET});
    Logger::raw(std::string{C_RESET} +
                "    3) Close this window to stop the server." +
                std::string{C_RESET});
    Logger::raw("");
    Logger::rule();
    Logger::raw("");
}

struct CliOptions {
    int         port      = kDefaultPort;
    std::string bind_addr = "0.0.0.0";
    std::string pidfile;                   // optional; if set, write JSON {pid,port,startedAt}
    std::string web_root;                  // optional; the renderer build phone remote serves
    bool        silent = false;            // --silent: no console, a tray icon instead
    bool        verbose   = false;
    int         start_delay_ms = 0;        // wait before binding (crash-restart uses this)

    // Engine / control-server overrides. Deliberately optional: an unset value
    // means "keep whatever EngineConfig / ControlServerConfig defaults to", so
    // those defaults live in exactly one place and improving them doesn't
    // require touching the CLI.
    std::optional<audio::SampleRate>         mix_sample_rate;
    std::optional<audio::FrameCount>         render_block;
    std::optional<audio::FrameCount>         ring_blocks;
    std::optional<audio::MasterChannelIndex> master_channels;
    std::optional<std::uint32_t>             max_buses;
    std::optional<float>                     master_ceiling_db;
    std::optional<std::size_t>               meter_broadcast_hz;
    std::optional<std::size_t>               max_upload_bytes;

    // Server policy. Both keep the pre-2.5 behaviour when unset, so the knobs
    // appear without the posture changing on upgrade.
    std::vector<std::string>                 fs_browse_roots;   // empty = unrestricted
    std::optional<std::string>               cors_allow_origin; // unset = "*"

    // Refuse every write to liveplay.json through the API (R3). Off by default,
    // like every other posture knob in this server.
    bool lock_server_config = false;

    // Which tier last set each key. The settings page needs this or it lies:
    // the desktop app always launches with --port, so a port field that wrote
    // the file and said nothing would look like it worked and change nothing.
    // Absent means nobody set it and the built-in default stands.
    std::map<std::string, core::ServerConfig::Source, std::less<>> sources;

    void mark(std::string_view key, core::ServerConfig::Source s) {
        sources[std::string{key}] = s;
    }
};

// Split a platform-delimited path list (';' on Windows, ':' elsewhere, to match
// PATH), dropping empty segments so a trailing delimiter is harmless.
static std::vector<std::string> split_path_list(const std::string& raw) {
#if defined(_WIN32)
    constexpr char kSep = ';';
#else
    constexpr char kSep = ':';
#endif
    std::vector<std::string> out;
    std::string cur;
    for (const char c : raw) {
        if (c == kSep) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// Numeric option parsing. Unlike a bare stoi, a value that is unparseable or
// out of range is reported and then discarded, so a typo leaves the default in
// place rather than silently misconfiguring the engine.
template <typename T>
std::optional<T> parse_ranged(std::string_view name, const char* raw,
                              long long lo, long long hi) {
    long long v = 0;
    try {
        v = std::stoll(std::string{raw});
    } catch (...) {
        Logger::warn("{}: '{}' is not a number - ignoring, using default", name, raw);
        return std::nullopt;
    }
    if (v < lo || v > hi) {
        Logger::warn("{}: {} is outside the supported range [{}, {}] - ignoring, "
                     "using default", name, v, lo, hi);
        return std::nullopt;
    }
    return static_cast<T>(v);
}

std::optional<float> parse_ranged_db(std::string_view name, const char* raw,
                                     double lo, double hi) {
    double v = 0.0;
    try {
        v = std::stod(std::string{raw});
    } catch (...) {
        Logger::warn("{}: '{}' is not a number - ignoring, using default", name, raw);
        return std::nullopt;
    }
    if (v < lo || v > hi) {
        Logger::warn("{}: {} dB is outside the supported range [{}, {}] - ignoring, "
                     "using default", name, v, lo, hi);
        return std::nullopt;
    }
    return static_cast<float>(v);
}

// Crash-resume state read from .crash-resume.json on startup.
struct CrashResume {
    std::string project_file;
    std::string item_uuid;
    double      position_sec = 0.0;
};

// ---------------------------------------------------------------------------
// liveplay.json — boot configuration
// ---------------------------------------------------------------------------
// A file beside the executable, next to outputs.json, holding what an
// installation wants every launch to have. The alternative is a shortcut with
// nine flags on it, and policy that has to survive a reinstall, a
// crash-restart, and whoever launches the server next does not belong in a
// shortcut.
//
// SPARSE on purpose: an absent key means "not set", NOT "the default". A file
// written today therefore keeps taking improved defaults rather than freezing
// this version's. It is also why the server never writes this file — nothing it
// wrote could tell an operator's deliberate choice apart from whatever default
// happened to be current the day the file was created.
//
// Precedence, lowest first:
//     built-in default  <  liveplay.json  <  environment  <  command line
// The file is where an installation states its posture, the environment is
// where a launcher varies it, and a flag is a person overriding both on
// purpose — so the flag wins.
// The key list, the ranges and the schema version now live in
// core::ServerConfig, because P3 gave the file a second reader and a writer:
// GET /api/server/config renders the settings form from the same list this
// validates against, and PATCH writes through the same validator. Keeping a
// private copy here would mean a key could be editable in the UI and dropped
// on the way in, which is the failure that list was made to prevent.
using core::kConfigSchemaVersion;

// Fold whatever `path` validly contains into `opts`.
//
// Every problem is reported and then survived: a malformed file, a wrong type,
// an out-of-range number and an unknown key each cost that one key and nothing
// else. A server that refuses to boot over a typo is worse than one that boots
// on a default and says so — this one is routinely started by a shortcut with
// nobody watching the console.
void apply_config_file(CliOptions& opts, const std::filesystem::path& path) {
    std::ifstream f{path};
    if (!f) {
        Logger::warn("liveplay.json: cannot open '{}' - continuing without it",
                     liveplay::util::path_to_utf8(path));
        return;
    }
    nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        Logger::error("liveplay.json: not a valid JSON object - the WHOLE file is "
                      "ignored, and every setting in it falls back to its default");
        return;
    }

    const int ver = j.value("schema_version", kConfigSchemaVersion);
    if (ver > kConfigSchemaVersion) {
        Logger::warn("liveplay.json declares schema_version {} and this server knows {}. "
                     "Reading what it recognises; anything newer is reported as unknown.",
                     ver, kConfigSchemaVersion);
    }

    for (auto it = j.begin(); it != j.end(); ++it) {
        if (it.key() == "schema_version") continue;
        if (it.key() == "lockServerConfig") continue;   // read below, not a Field
        if (!core::ServerConfig::find(it.key())) {
            Logger::warn("liveplay.json: unknown key '{}' - ignored. Run with --help "
                         "for the keys this server reads.", it.key());
        }
    }

    // R3's lock. Readable from the file so a venue can set it without changing
    // how its shortcut launches the server; deliberately NOT writable through
    // the API, which is what makes it a lock rather than a preference.
    if (const auto it = j.find("lockServerConfig"); it != j.end()) {
        if (it->is_boolean()) opts.lock_server_config = it->get<bool>();
        else Logger::warn("liveplay.json: 'lockServerConfig' must be true or false - ignoring");
    }

    // Every value goes through ServerConfig::validate, which is the same check
    // PATCH /api/server/config applies. A value cannot be legal by one door and
    // rejected by the other, and the log line reads the same either way.
    const auto accept = [&](const char* key) -> std::optional<nlohmann::json> {
        const auto it = j.find(key);
        if (it == j.end()) return std::nullopt;
        std::string why;
        auto v = core::ServerConfig::validate(key, *it, why);
        if (!v) {
            // The reason is composed by ServerConfig::validate, so the console
            // at boot and the settings page say the same thing about the same
            // value — including the range, which is what makes the line
            // actionable rather than merely accurate.
            Logger::warn("liveplay.json: '{}' {} - ignoring, using default", key, why);
            return std::nullopt;
        }
        opts.mark(key, core::ServerConfig::Source::File);
        return v;
    };
    const auto num = [&](const char* key, long long, long long)
            -> std::optional<long long> {
        if (auto v = accept(key)) return v->get<long long>();
        return std::nullopt;
    };
    const auto real = [&](const char* key, double, double) -> std::optional<double> {
        if (auto v = accept(key)) return v->get<double>();
        return std::nullopt;
    };
    const auto text = [&](const char* key) -> std::optional<std::string> {
        if (auto v = accept(key)) return v->get<std::string>();
        return std::nullopt;
    };

    if (auto v = num("port", 1, 65535))              opts.port = static_cast<int>(*v);
    if (auto v = text("bind"))                       opts.bind_addr = *v;
    if (auto v = num("meterHz", 1, 120))
        opts.meter_broadcast_hz = static_cast<std::size_t>(*v);
    if (auto v = num("maxUploadMb", 1, 8'192))
        opts.max_upload_bytes = static_cast<std::size_t>(*v) * 1024ull * 1024ull;
    if (auto v = num("mixSampleRate", 8'000, 192'000))
        opts.mix_sample_rate = static_cast<audio::SampleRate>(*v);
    if (auto v = num("renderBlock", 32, 8'192))
        opts.render_block = static_cast<audio::FrameCount>(*v);
    if (auto v = num("ringBlocks", 2, 512))
        opts.ring_blocks = static_cast<audio::FrameCount>(*v);
    if (auto v = num("masterChannels", audio::kMinMasterChannels, 1'024))
        opts.master_channels = static_cast<audio::MasterChannelIndex>(*v);
    if (auto v = num("maxBuses", 2, 512))
        opts.max_buses = static_cast<std::uint32_t>(*v);
    if (auto v = real("masterCeilingDb", -24.0, 0.0))
        opts.master_ceiling_db = static_cast<float>(*v);
    if (auto v = text("corsOrigin"))                 opts.cors_allow_origin = *v;

    // An array rather than a delimited string: this is a file, so there is no
    // shell to quote around and no reason to inherit PATH's separator problem.
    // validate() already dropped junk entries and refuses a list that survived
    // as empty — [] would read as "unrestricted", which is the opposite of what
    // anyone editing fsRoots meant.
    if (auto v = accept("fsRoots")) {
        std::vector<std::string> roots;
        for (const auto& entry : *v) roots.push_back(entry.get<std::string>());
        if (!roots.empty()) opts.fs_browse_roots = std::move(roots);
    }

    if (auto v = accept("verbose")) opts.verbose = v->get<bool>();
}

// Where to read boot configuration from, and whether a person named it.
//
// An explicitly named file that is missing is a mistake worth saying out loud;
// the default file being absent is the ordinary case and says nothing.
struct ConfigChoice {
    std::filesystem::path path;
    bool                  explicitly_named = false;
};

ConfigChoice choose_config_path(int argc, char** argv,
                                const std::filesystem::path& data_dir) {
    // Scanned ahead of the main loop: the config file has to be read before the
    // flags that override it, so it cannot wait its turn in argv order.
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string_view{argv[i]} == "--config" && *argv[i + 1]) {
            return {liveplay::util::utf8_to_path(argv[i + 1]), true};
        }
    }
    if (const char* v = std::getenv("LIVEPLAY_CONFIG")) {
        if (*v) return {liveplay::util::utf8_to_path(v), true};
    }
    return {data_dir / "liveplay.json", false};
}

// True if a file can actually be created in `dir`. Tried rather than reasoned
// about: POSIX permissions, a read-only mount (the AppImage) and Program Files
// ACLs all give the same answer to an attempt, and none of them to stat().
bool dir_is_writable(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto probe = dir / ".liveplay-write-probe";
    {
        std::ofstream f{probe, std::ios::binary | std::ios::trunc};
        if (!f) return false;
    }
    std::filesystem::remove(probe, ec);
    return true;
}

// This person's own place for the server's files, used when the executable's
// folder cannot be written. Empty if the platform gives us nothing to go on.
std::filesystem::path per_user_data_dir() {
#if defined(_WIN32)
    if (const wchar_t* v = _wgetenv(L"APPDATA"); v && *v)
        return std::filesystem::path{v} / L"LivePlay Server";
#elif defined(__APPLE__)
    if (const char* v = std::getenv("HOME"); v && *v)
        return std::filesystem::path{v} / "Library" / "Application Support" / "LivePlay Server";
#else
    if (const char* v = std::getenv("XDG_CONFIG_HOME"); v && *v == '/')
        return std::filesystem::path{v} / "liveplay-server";
    if (const char* v = std::getenv("HOME"); v && *v)
        return std::filesystem::path{v} / ".config" / "liveplay-server";
#endif
    return {};
}

// Where the server keeps what it writes: liveplay.json (unless --config names
// another), users.json, outputs.json, prefs/, logs/ and the crash records.
//
// --data-dir, then LIVEPLAY_DATA_DIR, then beside the executable, which suits a
// portable or self-built server. A per-user directory is used instead when that
// folder cannot be written (the .deb under /opt, the AppImage's read-only
// mount, a per-machine Windows install), where every save used to fail (#76);
// and when it is part of an install, because the next update deletes it (see
// data_dir.hpp).
std::filesystem::path choose_data_dir(int argc, char** argv,
                                      const std::filesystem::path& exe_dir) {
    namespace fs = std::filesystem;
    const auto named = [](const fs::path& dir, const char* source) {
        if (!dir_is_writable(dir)) {
            Logger::warn("Data directory '{}' ({}) is not writable - settings, accounts "
                         "and preferences will fail to save.",
                         liveplay::util::path_to_utf8(dir), source);
        }
        return dir;
    };
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string_view{argv[i]} == "--data-dir" && *argv[i + 1])
            return named(liveplay::util::utf8_to_path(argv[i + 1]), "--data-dir");
    }
    if (const char* v = std::getenv("LIVEPLAY_DATA_DIR"); v && *v)
        return named(liveplay::util::utf8_to_path(v), "LIVEPLAY_DATA_DIR");

    const bool exe_dir_writable = dir_is_writable(exe_dir);
    if (exe_dir_writable && !liveplay::core::is_replaced_by_updates(exe_dir)) return exe_dir;

    const fs::path user_dir = per_user_data_dir();
    if (user_dir.empty() || !dir_is_writable(user_dir)) {
        if (exe_dir_writable) return exe_dir;
        Logger::warn("'{}' is not writable and no per-user directory is available - "
                     "settings, accounts and preferences will fail to save. Pass "
                     "--data-dir to choose one.",
                     liveplay::util::path_to_utf8(exe_dir));
        return exe_dir;
    }

    // A file an administrator placed beside the executable is still the
    // installation's intent; carry it over once rather than ignore it. Never
    // overwrite: after the first run the copy here is the one being edited.
    for (const auto& failure : liveplay::core::carry_over_data(exe_dir, user_dir)) {
        Logger::warn("Could not copy '{}' to '{}': {}",
                     liveplay::util::path_to_utf8(exe_dir),
                     liveplay::util::path_to_utf8(user_dir), failure);
    }
    return user_dir;
}

CliOptions parse_cli(int argc, char** argv, const std::filesystem::path& data_dir) {
    CliOptions opts;

    // The file first: it is the lowest of the three, so everything below can
    // simply overwrite what it set.
    {
        const ConfigChoice cfg = choose_config_path(argc, argv, data_dir);
        std::error_code ec;
        if (std::filesystem::exists(cfg.path, ec)) {
            Logger::info("Boot configuration: {}", liveplay::util::path_to_utf8(cfg.path));
            apply_config_file(opts, cfg.path);
        } else if (cfg.explicitly_named) {
            Logger::warn("Boot configuration '{}' does not exist - continuing with "
                         "defaults. A named config that isn't there is almost always "
                         "a typo, not an empty one.",
                         liveplay::util::path_to_utf8(cfg.path));
        }
    }

    // Environment next so that a CLI flag always wins, regardless of order.
    // Each success marks its key, so the settings page can say "this is set by
    // the environment — editing the file here will not take effect" rather than
    // offering an edit that silently does nothing.
    const auto env_src = core::ServerConfig::Source::Env;
    if (const char* v = std::getenv("LIVEPLAY_PORT")) {
        if (auto p = parse_ranged<int>("LIVEPLAY_PORT", v, 1, 65535)) {
            opts.port = *p; opts.mark("port", env_src);
        }
    }
    if (const char* v = std::getenv("LIVEPLAY_MIX_SAMPLE_RATE")) {
        opts.mix_sample_rate = parse_ranged<audio::SampleRate>(
            "LIVEPLAY_MIX_SAMPLE_RATE", v, 8'000, 192'000);
        if (opts.mix_sample_rate) opts.mark("mixSampleRate", env_src);
    }
    if (const char* v = std::getenv("LIVEPLAY_RENDER_BLOCK")) {
        opts.render_block = parse_ranged<audio::FrameCount>(
            "LIVEPLAY_RENDER_BLOCK", v, 32, 8'192);
        if (opts.render_block) opts.mark("renderBlock", env_src);
    }
    if (const char* v = std::getenv("LIVEPLAY_RING_BLOCKS")) {
        opts.ring_blocks = parse_ranged<audio::FrameCount>(
            "LIVEPLAY_RING_BLOCKS", v, 2, 512);
        if (opts.ring_blocks) opts.mark("ringBlocks", env_src);
    }
    if (const char* v = std::getenv("LIVEPLAY_MASTER_CHANNELS")) {
        opts.master_channels = parse_ranged<audio::MasterChannelIndex>(
            "LIVEPLAY_MASTER_CHANNELS", v, audio::kMinMasterChannels, 1'024);
        if (opts.master_channels) opts.mark("masterChannels", env_src);
    }
    if (const char* v = std::getenv("LIVEPLAY_MAX_BUSES")) {
        opts.max_buses = parse_ranged<std::uint32_t>("LIVEPLAY_MAX_BUSES", v, 2, 512);
        if (opts.max_buses) opts.mark("maxBuses", env_src);
    }
    if (const char* v = std::getenv("LIVEPLAY_MASTER_CEILING_DB")) {
        opts.master_ceiling_db = parse_ranged_db(
            "LIVEPLAY_MASTER_CEILING_DB", v, -24.0, 0.0);
        if (opts.master_ceiling_db) opts.mark("masterCeilingDb", env_src);
    }
    if (const char* v = std::getenv("LIVEPLAY_METER_HZ")) {
        opts.meter_broadcast_hz = parse_ranged<std::size_t>(
            "LIVEPLAY_METER_HZ", v, 1, 120);
        if (opts.meter_broadcast_hz) opts.mark("meterHz", env_src);
    }
    if (const char* v = std::getenv("LIVEPLAY_FS_ROOTS")) {
        opts.fs_browse_roots = split_path_list(v);
        if (!opts.fs_browse_roots.empty()) opts.mark("fsRoots", env_src);
    }
    if (const char* v = std::getenv("LIVEPLAY_CORS_ORIGIN")) {
        if (*v) { opts.cors_allow_origin = std::string{v}; opts.mark("corsOrigin", env_src); }
    }
    if (const char* v = std::getenv("LIVEPLAY_MAX_UPLOAD_MB")) {
        if (auto mb = parse_ranged<std::size_t>("LIVEPLAY_MAX_UPLOAD_MB", v, 1, 8'192)) {
            opts.max_upload_bytes = *mb * 1024ull * 1024ull;
            opts.mark("maxUploadMb", env_src);
        }
    }
    // The lock has no Field and no settings-page row — it is the thing that
    // turns the page read-only, so it can only be set from outside it.
    if (const char* v = std::getenv("LIVEPLAY_LOCK_SERVER_CONFIG")) {
        const std::string_view s{v};
        opts.lock_server_config = (s == "1" || s == "true" || s == "yes" || s == "on");
    }

    // Whether the command line has supplied any --fs-root yet; see below.
    bool cli_roots_seen = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        // Returns the next argv entry, or nullptr if the flag was given without
        // a value (in which case the default is left untouched).
        const auto next_value = [&]() -> const char* {
            if (i + 1 < argc) return argv[++i];
            Logger::warn("{}: missing value - ignoring", a);
            return nullptr;
        };
        // Every branch that actually applies a value also marks its key, so the
        // settings page can tell an operator that a field is being overridden
        // at launch instead of offering an edit that does nothing. The desktop
        // app always passes --port, which is precisely the case that would
        // otherwise mislead.
        const auto cli = core::ServerConfig::Source::Cli;
        const auto next = [&](int& dst, long long lo, long long hi, const char* key) {
            if (const char* v = next_value()) {
                if (auto p = parse_ranged<int>(a, v, lo, hi)) { dst = *p; opts.mark(key, cli); }
            }
        };
        if (a == "--port" || a == "-p") {
            next(opts.port, 1, 65535, "port");
        } else if (a == "--bind" || a == "-b") {
            if (const char* v = next_value()) { opts.bind_addr = v; opts.mark("bind", cli); }
        } else if (a == "--lock-server-config") {
            // R3. Refuses every write through PATCH /api/server/config and
            // makes the settings page render read-only, saying why. Off by
            // default, like every other posture knob here.
            opts.lock_server_config = true;
        } else if (a == "--pidfile") {
            if (const char* v = next_value()) opts.pidfile = v;
        } else if (a == "--web-root") {
            if (const char* v = next_value()) opts.web_root = v;
        } else if (a == "--silent") {
            // Acted on before parse_cli runs (see main); consumed here so it
            // is not reported as unknown.
            opts.silent = true;
        } else if (a == "--start-delay-ms") {
            // No mark: not a config-file key, so it has no settings-page row.
            next(opts.start_delay_ms, 0, 600'000, "startDelayMs");
        } else if (a == "--mix-sample-rate") {
            if (const char* v = next_value()) {
                opts.mix_sample_rate =
                    parse_ranged<audio::SampleRate>(a, v, 8'000, 192'000);
                if (opts.mix_sample_rate) opts.mark("mixSampleRate", cli);
            }
        } else if (a == "--render-block") {
            if (const char* v = next_value()) {
                opts.render_block = parse_ranged<audio::FrameCount>(a, v, 32, 8'192);
                if (opts.render_block) opts.mark("renderBlock", cli);
            }
        } else if (a == "--ring-blocks") {
            // How far ahead of the device the engine runs, in render blocks.
            // This is the output latency; raise it only on a machine that
            // genuinely stutters.
            if (const char* v = next_value()) {
                opts.ring_blocks = parse_ranged<audio::FrameCount>(a, v, 2, 512);
                if (opts.ring_blocks) opts.mark("ringBlocks", cli);
            }
        } else if (a == "--master-channels") {
            if (const char* v = next_value()) {
                opts.master_channels = parse_ranged<audio::MasterChannelIndex>(
                    a, v, audio::kMinMasterChannels, 1'024);
                if (opts.master_channels) opts.mark("masterChannels", cli);
            }
        } else if (a == "--max-buses") {
            if (const char* v = next_value()) {
                opts.max_buses = parse_ranged<std::uint32_t>(a, v, 2, 512);
                if (opts.max_buses) opts.mark("maxBuses", cli);
            }
        } else if (a == "--master-ceiling-db") {
            if (const char* v = next_value()) {
                opts.master_ceiling_db = parse_ranged_db(a, v, -24.0, 0.0);
                if (opts.master_ceiling_db) opts.mark("masterCeilingDb", cli);
            }
        } else if (a == "--meter-hz") {
            if (const char* v = next_value()) {
                opts.meter_broadcast_hz = parse_ranged<std::size_t>(a, v, 1, 120);
                if (opts.meter_broadcast_hz) opts.mark("meterHz", cli);
            }
        } else if (a == "--max-upload-mb") {
            if (const char* v = next_value()) {
                if (auto mb = parse_ranged<std::size_t>(a, v, 1, 8'192)) {
                    opts.max_upload_bytes = *mb * 1024ull * 1024ull;
                    opts.mark("maxUploadMb", cli);
                }
            }
        } else if (a == "--config" || a == "--data-dir") {
            // Already read, ahead of everything else — see choose_config_path
            // and choose_data_dir. Consumed here only so the value isn't
            // mistaken for a flag.
            next_value();
        } else if (a == "--fs-root") {
            // Repeatable, so a shell can pass paths containing the list
            // separator without quoting games. The FIRST one clears whatever
            // the file or the environment set: repeating a flag builds one
            // list, but a flag still overrides a lower tier rather than
            // extending it, or `--fs-root` could only ever widen an
            // installation's jail and never narrow it.
            if (const char* v = next_value()) {
                if (*v) {
                    if (!cli_roots_seen) { opts.fs_browse_roots.clear(); cli_roots_seen = true; }
                    opts.fs_browse_roots.emplace_back(v);
                    opts.mark("fsRoots", cli);
                }
            }
        } else if (a == "--cors-origin") {
            if (const char* v = next_value()) {
                if (*v) { opts.cors_allow_origin = std::string{v}; opts.mark("corsOrigin", cli); }
            }
        } else if (a == "--verbose" || a == "-v") {
            opts.verbose = true;
            opts.mark("verbose", cli);
        } else if (a == "--help" || a == "-h") {
            const audio::EngineConfig      eng_defaults;
            const net::ControlServerConfig srv_defaults;
            std::printf(
                "Usage: %s [options]\n"
                "\n"
                "Server:\n"
                "  -p, --port <port>     Port to listen on (default %d)\n"
                "  -b, --bind <addr>     Interface to bind (default 0.0.0.0)\n"
                "      --pidfile <path>  Write JSON {pid,port,startedAt} after binding\n"
                "      --web-root <dir>  The built renderer, served to phones and tablets\n"
                "                        while phone remote is switched on (off by default)\n"
                "      --silent          Run without a console window, showing an icon in\n"
                "                        the system tray (menu bar on macOS) instead\n"
                "      --start-delay-ms <n>  Wait <n> ms before binding (used by crash-restart)\n"
                "      --meter-hz <n>    WebSocket meter push rate, 1-120 (default %zu)\n"
                "      --max-upload-mb <n>  Max upload size in MiB, 1-8192 (default %zu)\n"
                "\n"
                "Engine (applied at boot; the engine cannot be re-initialised later):\n"
                "      --mix-sample-rate <hz>  Mix sample rate, 8000-192000 (default %u)\n"
                "      --render-block <frames> Render block size, 32-8192 (default %llu)\n"
                "      --ring-blocks <n>       Output latency in render blocks, 2-512.\n"
                "                        Raise it only on a machine that genuinely stutters.\n"
                "      --master-channels <n>   Master bus width, %u-1024 (default %u)\n"
                "      --max-buses <n>         Max simultaneous mixer strips, 2-512 (default %u)\n"
                "      --master-ceiling-db <db>  Limiter ceiling, -24.0-0.0 (default %.1f)\n"
                "\n"
                "Security (both default to the pre-2.5 behaviour, so an upgrade changes\n"
                "nothing until you set them):\n"
                "      --fs-root <path>  Confine the filesystem API to <path>. Repeatable.\n"
                "                        Unset, the API can reach the whole filesystem.\n"
                "      --cors-origin <origin>  Access-Control-Allow-Origin value\n"
                "                        (default \"*\", i.e. any origin may call this server)\n"
                "      --lock-server-config  Refuse every write to liveplay.json through\n"
                "                        the API, and make the settings page read-only.\n"
                "                        Set it on a machine whose posture is not the\n"
                "                        operators' to change; it cannot be turned off\n"
                "                        remotely, which is the point.\n"
                "\n"
                "Diagnostics:\n"
                "  -v, --verbose         Enable debug-level logging\n"
                "  -h, --help            Show this help and exit\n"
                "      --config <path>   Read boot configuration from <path> instead of\n"
                "                        liveplay.json in the data directory\n"
                "      --data-dir <path> Keep liveplay.json, users.json, outputs.json,\n"
                "                        prefs/ and logs/ in <path> (also LIVEPLAY_DATA_DIR).\n"
                "                        Default: beside this executable, or a per-user\n"
                "                        directory when that folder is read-only\n"
                "\n"
                "Every option above can also be set via environment variable using the\n"
                "LIVEPLAY_ prefix (LIVEPLAY_PORT, LIVEPLAY_MIX_SAMPLE_RATE, ...), or in a\n"
                "liveplay.json in the data directory. Precedence, lowest first:\n"
                "\n"
                "    built-in default  <  liveplay.json  <  environment  <  command line\n"
                "\n"
                "Out-of-range values are reported and ignored rather than silently applied,\n"
                "whichever door they came in by. The config file is sparse: a key it does\n"
                "not mention is not set, so an installation keeps taking improved defaults\n"
                "instead of freezing this version's. The server writes it ONLY through\n"
                "PATCH /api/server/config, and only the keys that request names, so an\n"
                "edit made in the settings page cannot quietly freeze every other default.\n"
                "\n"
                "Config keys (schema_version %d), each the same value as its flag:\n",
                LIVEPLAY_SERVER_NAME, kDefaultPort,
                srv_defaults.meter_broadcast_hz,
                srv_defaults.max_upload_bytes / (1024ull * 1024ull),
                eng_defaults.mix_sample_rate,
                static_cast<unsigned long long>(eng_defaults.render_block),
                audio::kMinMasterChannels, eng_defaults.master_channels,
                eng_defaults.max_mixer_channels,
                static_cast<double>(eng_defaults.master_ceiling_db),
                kConfigSchemaVersion);
            // Printed from the same list the file is validated against, so a
            // key can never be readable and undocumented, or documented and
            // rejected.
            for (const auto& f : core::ServerConfig::schema()) {
                std::printf("      %-16s %s\n",
                            std::string{f.key}.c_str(), std::string{f.flag}.c_str());
            }
            std::printf("      %-16s %s\n", "lockServerConfig", "--lock-server-config");
            std::exit(0);
        }
    }
    return opts;
}

// ---------------------------------------------------------------------------
// Port conflict helpers
// ---------------------------------------------------------------------------

// Returns true if the given address:port is already bound by another process.
static bool is_port_in_use(const std::string& addr, uint16_t port) {
#if defined(_WIN32)
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    // Exclusive, not SO_REUSEADDR: on Windows that one lets a second listener
    // bind a port that is already being served, so the probe reported every
    // port free and two servers could end up running on 4480.
    BOOL opt = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&opt), sizeof(opt));
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    inet_pton(AF_INET, addr.c_str(), &sa.sin_addr);
    bool in_use = (::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == SOCKET_ERROR);
    ::closesocket(s);
    return in_use;
#else
    int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    inet_pton(AF_INET, addr.c_str(), &sa.sin_addr);
    bool in_use = (::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0);
    ::close(s);
    return in_use;
#endif
}

#if !defined(_WIN32)
// Returns the PID string of the process holding tcp:PORT, or "" if unknown.
static std::string find_pid_on_port(uint16_t port) {
    char cmd[128];
    std::snprintf(cmd, sizeof(cmd), "lsof -ti tcp:%u -sTCP:LISTEN 2>/dev/null", static_cast<unsigned>(port));
    FILE* fp = popen(cmd, "r");
    if (!fp) return {};
    char buf[64] = {};
    const bool got = (fgets(buf, sizeof(buf) - 1, fp) != nullptr);
    pclose(fp);
    if (!got) return {};
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    for (char c : s) if (!std::isdigit(static_cast<unsigned char>(c))) return {};
    return s;
}

#  if defined(__APPLE__)
// Shows a GUI dialog via osascript when no terminal is available (e.g. standalone
// .app bundle with LSUIElement=true). Returns true if the user chose to kill the
// existing process.
static bool show_macos_port_conflict_dialog(int port, const std::string& pid) {
    char cmd[1024];
    // Use multiple -e flags to avoid embedded-newline quoting headaches.
    // PID is validated as all-digits before this call, so no injection risk.
    std::snprintf(cmd, sizeof(cmd),
        "osascript"
        " -e 'set msg to \"LivePlay Server: port %d is already in use (PID %s).\""
              " & return & return & \"Kill the existing server and start a new one?\"'"
        " -e 'tell application \"System Events\" to set r to button returned of"
              " (display dialog msg buttons {\"Quit\", \"Kill & Restart\"}"
              " default button \"Kill & Restart\")'"
        " -e 'r'"
        " 2>/dev/null",
        port, pid.c_str());
    FILE* fp = popen(cmd, "r");
    if (!fp) return false;
    char buf[64] = {};
    const bool got = (fgets(buf, sizeof(buf) - 1, fp) != nullptr);
    pclose(fp);
    if (!got) return false;
    std::string result(buf);
    while (!result.empty() && (result.back() == '\n' || result.back() == '\r'))
        result.pop_back();
    return result == "Kill & Restart";
}
#  endif // __APPLE__
#endif // !_WIN32

} // namespace

// One argument as the crash restart must spell it: it goes back through a
// command line (CreateProcess) or a shell, and a --data-dir has spaces in it.
static std::string quote_argument(const std::string& arg) {
#if defined(_WIN32)
    if (!arg.empty() && arg.find_first_of(" \t") == std::string::npos) return arg;
    // A backslash before the closing quote would escape it: "C:\Show\" .
    std::string out = "\"" + arg;
    for (auto i = arg.size(); i > 0 && arg[i - 1] == '\\'; --i) out += '\\';
    return out + "\"";
#else
    return liveplay::shell_quote(arg);
#endif
}

int server_main(int argc, char** argv) {
    using namespace liveplay;
    namespace audio = liveplay::audio;
    namespace core  = liveplay::core;
    namespace net   = liveplay::net;

#if defined(_WIN32)
    SetConsoleTitle(L"LivePlay Server");
    Logger::disable_console_selection();
    // Set the taskbar icon to the embedded IDI_APPICON resource. Console
    // windows use conhost.exe's icon by default; we must push ours explicitly.
    {
        // Resource ordinal 1 matches IDI_APPICON from winresrc.h / server.rc
        HICON hIcon = static_cast<HICON>(
            LoadImage(GetModuleHandle(nullptr), MAKEINTRESOURCE(1),
                      IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
        if (hIcon) {
            HWND hwnd = GetConsoleWindow();
            if (hwnd) {
                SendMessage(hwnd, WM_SETICON, ICON_BIG,   reinterpret_cast<LPARAM>(hIcon));
                SendMessage(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hIcon));
            }
        }
    }
#endif

    Logger::init();

    // ------------------------------------------------------------------
    // Locate our own executable; used by the crash handler for auto-restart,
    // and by parse_cli to find liveplay.json — which is why this runs first.
    // ------------------------------------------------------------------
    std::filesystem::path exe_dir;
    std::string exe_path_str;
    {
        std::error_code ec;
        exe_dir = std::filesystem::current_path(ec);
#if defined(_WIN32)
        wchar_t exe_path_w[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exe_path_w, MAX_PATH) > 0) {
            const std::filesystem::path p{exe_path_w};
            exe_dir      = p.parent_path();
            exe_path_str = p.string();
        }
#elif defined(__linux__)
        char buf[4096] = {};
        const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n > 0) {
            exe_path_str = std::string{buf, static_cast<std::size_t>(n)};
            exe_dir      = std::filesystem::path{exe_path_str}.parent_path();
        }
#elif defined(__APPLE__)
        {
            uint32_t sz = 4096;
            std::string p(sz, '\0');
            if (_NSGetExecutablePath(p.data(), &sz) == 0) {
                p.resize(std::strlen(p.c_str()));
                exe_path_str = p;
                exe_dir      = std::filesystem::path{p}.parent_path();
            }
        }
#endif
        if (exe_path_str.empty() && argv && argv[0])
            exe_path_str = argv[0];
    }

    const std::filesystem::path data_dir = choose_data_dir(argc, argv, exe_dir);
    const CliOptions opts = parse_cli(argc, argv, data_dir);
    if (opts.verbose) Logger::set_min_level(LogLevel::Debug);
    Logger::info("Data directory: {}", util::path_to_utf8(data_dir));

    // Rebuild the original arg string (argv[1..]) so a restarted instance
    // inherits the same port / bind / verbose flags. Skip --pidfile (the new
    // instance writes its own) but keep everything else.
    std::string restart_args;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a{argv[i]};
        if ((a == "--pidfile") && i + 1 < argc) { ++i; continue; }
        if (!restart_args.empty()) restart_args += ' ';
        restart_args += quote_argument(argv[i]);
    }

    // Crash logs go to data_dir/crash-logs by default; set_crash_project_dir
    // overrides this to <project_dir>/logs/ once a project is open.
    install_crash_handlers((data_dir / "crash-logs").string());
    set_crash_exe_info(exe_path_str, restart_args);
    set_crash_resume_file((data_dir / ".crash-resume.json").string());

    // Mirror the session to a persistent, size-rotated log file so operators
    // have history even when stdout isn't captured (server launched by the
    // Electron client). Best-effort; console logging is unaffected on failure.
    Logger::set_log_file((data_dir / "logs" / "liveplay-server.log").string());
    tray::set_log_file(util::path_to_utf8(data_dir / "logs" / "liveplay-server.log"));

    // Crash-loop protection. Read the persisted consecutive-crash count left by
    // any crashing predecessor; after kMaxConsecutiveCrashes back-to-back
    // crashes the handler stops auto-restarting so a deterministic fault (e.g. a
    // bad crash-resume project) can't relaunch forever. The count is reset once
    // this instance has run healthily (see the heartbeat loop) or shuts cleanly.
    constexpr int kMaxConsecutiveCrashes = 5;
    constexpr int kCrashGuardHealthySec  = 30;
    int prior_crash_count = 0;
    {
        std::ifstream cf{(data_dir / ".crash-count").string()};
        int v = 0;
        if (cf && (cf >> v) && v > 0) prior_crash_count = v;
    }
    set_crash_restart_guard((data_dir / ".crash-count").string(),
                            prior_crash_count, kMaxConsecutiveCrashes);
    if (prior_crash_count > 0) {
        Logger::warn("Recovered from a crash ({} consecutive). Auto-restart disables after {}.",
                     prior_crash_count, kMaxConsecutiveCrashes);
    }
    // Keep only the most recent crash logs in the fallback dir (project /logs/
    // crash logs are pruned by the project itself).
    prune_crash_logs((data_dir / "crash-logs").string(), 20);

    // ------------------------------------------------------------------
    // Check for a crash-resume file left by a previous crashed instance.
    // ------------------------------------------------------------------
    std::optional<CrashResume> crash_resume;
    {
        const std::filesystem::path resume_path = data_dir / ".crash-resume.json";
        std::error_code ec;
        if (std::filesystem::exists(resume_path, ec)) {
            try {
                std::ifstream f{resume_path};
                if (f) {
                    nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
                    if (!j.is_discarded()) {
                        CrashResume cr;
                        cr.project_file  = j.value("projectFile",  std::string{});
                        cr.item_uuid     = j.value("itemUuid",      std::string{});
                        cr.position_sec  = j.value("positionSec",   0.0);
                        if (!cr.project_file.empty()) {
                            crash_resume = std::move(cr);
                            Logger::warn("Crash-resume: reloading '{}' and resuming playback.",
                                         crash_resume->project_file);
                        }
                    }
                }
            } catch (...) {}
            std::filesystem::remove(resume_path, ec);  // consume it
        }
    }

    install_signal_handlers();

    // ------------------------------------------------------------------
    // Crash-restart hand-off delay. A crashing instance spawns us immediately
    // and then exits to release the listening port; we wait here so the port
    // is free by the time we try to bind it (avoids a restart-vs-dying-parent
    // race that would otherwise make us exit on "port in use").
    // ------------------------------------------------------------------
    if (opts.start_delay_ms > 0) {
        Logger::info("Start delay: waiting {} ms before binding (crash-restart).",
                     opts.start_delay_ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(opts.start_delay_ms));
    }

    // ------------------------------------------------------------------
    // Port conflict check — give a clear diagnostic before Crow tries to
    // bind and emits a misleading "0.0.0.0:0" error.
    // ------------------------------------------------------------------
    if (is_port_in_use(opts.bind_addr, static_cast<uint16_t>(opts.port))) {
        Logger::error("Port {} is already in use.", opts.port);
#if !defined(_WIN32)
        const std::string existing_pid = find_pid_on_port(static_cast<uint16_t>(opts.port));
        if (!existing_pid.empty()) {
            Logger::warn("Another process (PID {}) is already bound to port {}.",
                         existing_pid, opts.port);
            bool kill_existing = false;
            if (isatty(STDIN_FILENO)) {
                // Interactive terminal — prompt the user directly.
                std::fprintf(stderr,
                    "\n  Options:\n"
                    "    [k] Kill the existing process and start this one\n"
                    "    [q] Quit  (keep the existing server running)\n"
                    "\n  Choice [k/q]: ");
                std::fflush(stderr);
                char choice = '\0';
                kill_existing = (std::scanf(" %c", &choice) == 1 &&
                                 (choice == 'k' || choice == 'K'));
            }
#  if defined(__APPLE__)
            else {
                // No terminal (e.g. standalone .app bundle) — use a GUI dialog.
                kill_existing = show_macos_port_conflict_dialog(opts.port, existing_pid);
            }
#  endif
            if (kill_existing) {
                const int target = std::stoi(existing_pid);
                ::kill(target, SIGTERM);
                std::this_thread::sleep_for(std::chrono::milliseconds(800));
                if (::kill(target, 0) == 0) ::kill(target, SIGKILL);
                Logger::info("Terminated PID {}. Starting new instance...", target);
            } else {
                Logger::info("Keeping existing server. Exiting.");
                return 0;
            }
        } else {
            Logger::error("Use --port <port> to choose a different port.");
            return 1;
        }
#else
        Logger::error("Use --port <port> to choose a different port, "
                      "or stop the existing server first.");
        return 1;
#endif
    }

    print_banner(opts.bind_addr, opts.port);

    Logger::info("Booting LivePlay server (build {} on {})",
                 LIVEPLAY_SERVER_VERSION, platform_tag());
    Logger::debug("CLI -> port={} bind={} verbose={}",
                  opts.port, opts.bind_addr, opts.verbose);

    // ------------------------------------------------------------------
    // Audio engine (Milestone 2)
    // ------------------------------------------------------------------
    audio::EngineConfig engine_cfg;
    if (opts.mix_sample_rate)   engine_cfg.mix_sample_rate   = *opts.mix_sample_rate;
    if (opts.render_block)      engine_cfg.render_block      = *opts.render_block;
    if (opts.ring_blocks)       engine_cfg.ring_blocks       = *opts.ring_blocks;
    if (opts.master_channels)   engine_cfg.master_channels   = *opts.master_channels;
    if (opts.max_buses)         engine_cfg.max_mixer_channels = *opts.max_buses;
    if (opts.master_ceiling_db) engine_cfg.master_ceiling_db = *opts.master_ceiling_db;

    auto engine = std::make_unique<audio::AudioEngine>(engine_cfg);
    if (!engine->start()) {
        Logger::error("Audio engine failed to start.");
        return 1;
    }
    Logger::success("Audio engine running ({} Hz mix, {} frame blocks, {} master ch).",
                    engine->config().mix_sample_rate,
                    engine->config().render_block,
                    engine->config().master_channels);

    // Enumerate devices for the operator's visibility (M3 will expose this
    // over REST so the client can pick).
    auto devices = engine->enumerate_devices();
    if (devices.empty()) {
        Logger::warn("No audio output devices detected.");
    } else {
        Logger::info("Detected {} playback device(s):", devices.size());
        for (auto& d : devices) {
            Logger::raw(std::string{"    "} +
                        (d.is_default ? "[default] " : "          ") +
                        d.display_name +
                        "  (" + std::to_string(d.channel_count) + " ch)");
        }
    }
    // ------------------------------------------------------------------
    // Project state + control plane (Milestone 3)
    // ------------------------------------------------------------------
    // Logical output name → hardware for this machine. Server-owned and kept
    // out of project files, so a show stays portable between venues.
    auto outputs = std::make_unique<core::OutputMap>();
    outputs->set_path(data_dir / "outputs.json");
    outputs->load();   // absent file is fine — names resolve by identity

    // The machine's own settings, now with a settings page behind them (P3).
    // Pointed at the same file parse_cli() already read, whichever one that
    // was — writing to liveplay.json in the data directory while --config
    // named a different file would edit a file nobody is reading.
    auto server_config = std::make_unique<core::ServerConfig>();
    server_config->set_path(choose_config_path(argc, argv, data_dir).path);
    server_config->set_locked(opts.lock_server_config);
    if (opts.lock_server_config) {
        Logger::info("Server configuration is LOCKED — PATCH /api/server/config will "
                     "refuse, and the settings page shows it read-only. Unlock at the "
                     "machine, not over the network.");
    }

    // Who may talk to this server. Machine-owned, beside outputs.json for the
    // same reason: the accounts belong to the rig, not to the show on it.
    // The key that seals credentials in show files (F-23). Machine-owned like
    // the accounts: it never travels with a show, so a show opened on another
    // rig asks for its credentials again instead of revealing them.
    core::secrets::set_key_path(data_dir / "secret.key");

    auto users = std::make_unique<core::UserStore>();
    users->set_path(data_dir / "users.json");
    users->load();   // absent file is the open posture, stated below
    if (users->corrupt()) {
        // Refusing to start is the right answer and the uncomfortable one. The
        // alternative is booting with an unreadable store, which the rest of
        // the server can only interpret as "no accounts" — turning a corrupt
        // file into an unlocked door at exactly the moment nobody is watching.
        // An operator who wants the server open can delete the file and mean it.
        Logger::error("users.json exists but could not be read. Refusing to start: "
                      "continuing would silently serve WITHOUT authentication. "
                      "Repair or delete '{}' to proceed.",
                      util::path_to_utf8(users->path()));
        engine->stop();
        return 1;
    }

    // Where a signed-in operator's own preferences live: theme, meter unit,
    // scroll-to-playing, transport keymap. One file per user, created on first
    // sign-in and never before — an installation that leaves authentication off
    // has nobody to keep preferences for and grows no directory here. There is
    // deliberately no load() to match: profiles fault in per user, so one bad
    // file costs one person's colours rather than the server's ability to boot.
    auto prefs = std::make_unique<core::UserPrefs>();
    prefs->set_dir(data_dir / "prefs");

    auto project = std::make_unique<core::ProjectState>(*engine, *outputs);
    auto backup  = std::make_unique<core::BackupManager>(*project);
    backup->start();

    net::ControlServerConfig server_cfg;
    server_cfg.bind_address = opts.bind_addr;
    server_cfg.port         = static_cast<std::uint16_t>(opts.port);
    if (opts.meter_broadcast_hz) server_cfg.meter_broadcast_hz = *opts.meter_broadcast_hz;
    if (opts.max_upload_bytes)   server_cfg.max_upload_bytes   = *opts.max_upload_bytes;
    server_cfg.fs_browse_roots = opts.fs_browse_roots;
    if (opts.cors_allow_origin)  server_cfg.cors_allow_origin  = *opts.cors_allow_origin;
    server_cfg.remote_access_file = liveplay::util::path_to_utf8(data_dir / "remote-access.json");
    server_cfg.web_root           = opts.web_root;

    // What is actually in force, and who set it. Built here because this is the
    // only place that has seen all four tiers resolve; the control server just
    // reports it. Every key in the schema appears, so the settings page can
    // render a complete form from one response and never has to guess at a
    // default it would then be asserting on the server's behalf.
    {
        const audio::EngineConfig      eng;
        const net::ControlServerConfig srv;
        nlohmann::json eff = nlohmann::json::object();
        eff["port"]            = opts.port;
        eff["bind"]            = opts.bind_addr;
        eff["meterHz"]         = opts.meter_broadcast_hz.value_or(srv.meter_broadcast_hz);
        eff["maxUploadMb"]     = opts.max_upload_bytes.value_or(srv.max_upload_bytes)
                                 / (1024ull * 1024ull);
        eff["mixSampleRate"]   = opts.mix_sample_rate.value_or(eng.mix_sample_rate);
        eff["renderBlock"]     = opts.render_block.value_or(eng.render_block);
        eff["ringBlocks"]      = engine_cfg.ring_blocks;
        eff["masterChannels"]  = opts.master_channels.value_or(eng.master_channels);
        eff["maxBuses"]        = opts.max_buses.value_or(eng.max_mixer_channels);
        eff["masterCeilingDb"] = opts.master_ceiling_db.value_or(eng.master_ceiling_db);
        eff["fsRoots"]         = opts.fs_browse_roots;
        eff["corsOrigin"]      = server_cfg.cors_allow_origin;
        eff["verbose"]         = opts.verbose;

        nlohmann::json src = nlohmann::json::object();
        for (const auto& [k, v] : opts.sources) {
            src[k] = core::ServerConfig::to_string(v);
        }
        server_cfg.boot_effective = std::move(eff);
        server_cfg.boot_sources   = std::move(src);
    }

    // State the posture at boot rather than leaving it implicit. Both defaults
    // are the permissive pre-2.5 behaviour, which is right for compatibility
    // and wrong for a server reachable off the box — so say so once, here,
    // where an integrator reading the log will find it.
    if (server_cfg.fs_browse_roots.empty()) {
        Logger::warn("Filesystem API is UNRESTRICTED — any client that can reach this "
                     "server can browse and read the whole filesystem. Set --fs-root "
                     "(repeatable) or LIVEPLAY_FS_ROOTS to confine it.");
    } else {
        for (const auto& r : server_cfg.fs_browse_roots)
            Logger::info("Filesystem API confined to '{}'", r);
    }
    if (server_cfg.cors_allow_origin == "*" && opts.bind_addr != "127.0.0.1") {
        Logger::warn("CORS allows any origin (*) while bound to {} — a page on any "
                     "site the operator visits can call this server. Set --cors-origin "
                     "to pin it.", opts.bind_addr);
    }
    if (!users->auth_required()) {
        // Two different open postures, and they must not read the same. "Nobody
        // has set this up yet" is the ordinary state of a fresh installation;
        // "there are accounts and somebody switched the door off" is a choice
        // that an operator could otherwise be living with unknowingly — they
        // would see accounts listed in the Users pane and reasonably assume a
        // login was being asked for. Naming it is the whole point of storing the
        // decision rather than emptying the store.
        if (users->user_count() > 0) {
            Logger::warn("Authentication is EXPLICITLY OFF while {} account(s) exist in "
                         "'{}' — this server is UNAUTHENTICATED and anyone who can reach "
                         "{}:{} can run the show. The accounts are intact; turn the login "
                         "back on from the client's Accounts pane, or with "
                         "PATCH /api/auth/required.",
                         users->user_count(), util::path_to_utf8(users->path()),
                         opts.bind_addr, opts.port);
        } else {
            Logger::warn("NO ACCOUNTS configured — this server is UNAUTHENTICATED. Anyone "
                         "who can reach {}:{} can run the show. Create the first account "
                         "(POST /api/users, or the client's setup screen) to require a "
                         "login; it is stored in '{}'.",
                         opts.bind_addr, opts.port, util::path_to_utf8(users->path()));
        }
    } else {
        Logger::info("Authentication is ON — {} account(s) in '{}'",
                     users->user_count(), util::path_to_utf8(users->path()));
        if (!users->has_admin()) {
            // The store forces the first account to admin, so reaching this
            // means the file was hand-edited. Say so rather than letting the
            // Server-tier routes quietly become unreachable to everyone.
            Logger::warn("No administrator in the user store — the output map, the "
                         "accounts and the client list cannot be changed by anyone. "
                         "Promote a user by editing '{}'.",
                         util::path_to_utf8(users->path()));
        }
    }

    auto server = std::make_unique<net::ControlServer>(*engine, *project, *outputs,
                                                       *users, *prefs, *server_config,
                                                       server_cfg);
    if (!server->start()) {
        Logger::error("Control server failed to start.");
        engine->stop();
        return 1;
    }

    // Write the pidfile so the Electron client can find the real server PID
    // when launched indirectly (e.g. via `cmd /c start`, which gives back the
    // PID of `cmd.exe`, not us). Failures here are non-fatal — the server
    // runs fine without a pidfile, the client just can't adopt it on restart.
    if (!opts.pidfile.empty()) {
        try {
            using clock = std::chrono::system_clock;
            const auto now = clock::now();
            const auto ts = std::chrono::duration_cast<std::chrono::seconds>(
                                now.time_since_epoch()).count();
            nlohmann::json j{
                {"pid",       static_cast<long long>(
#if defined(_WIN32)
                    GetCurrentProcessId()
#else
                    ::getpid()
#endif
                )},
                {"port",      opts.port},
                {"startedAt", static_cast<long long>(ts)},
            };
            std::ofstream f{opts.pidfile, std::ios::binary | std::ios::trunc};
            if (f) f << j.dump(2);
        } catch (const std::exception& ex) {
            Logger::warn("Failed to write pidfile '{}': {}", opts.pidfile, ex.what());
        }
    }

    // What the tray icon says this server is (a no-op without --silent).
    tray::set_status(std::format("Port {} \u00b7 PID {}", opts.port,
#if defined(_WIN32)
                                 GetCurrentProcessId()
#else
                                 ::getpid()
#endif
                                 ));

    // ------------------------------------------------------------------
    // LAN auto-discovery beacon — best-effort, non-fatal if it can't bind.
    // ------------------------------------------------------------------
    net::DiscoveryConfig disc_cfg;
    disc_cfg.advertised_port = static_cast<std::uint16_t>(opts.port);
    auto beacon = std::make_unique<net::DiscoveryBeacon>(*project, disc_cfg);
    if (!beacon->start()) {
        Logger::warn("LAN discovery beacon disabled (clients must connect by IP).");
    }

    // ------------------------------------------------------------------
    // Crash-resume: if a previous instance crashed with an open project,
    // reload it now. We wait for audio loading to finish before playing.
    // ------------------------------------------------------------------
    struct PendingResume {
        std::string item_uuid;
        double      position_sec = 0.0;
        std::chrono::steady_clock::time_point retry_after;
        int         attempts = 0;
    };
    std::optional<PendingResume> pending_resume;

    if (crash_resume) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto resume_fspath = util::utf8_to_path(crash_resume->project_file);
        if (fs::exists(resume_fspath, ec)) {
            Logger::info("Crash-resume: loading project '{}'", crash_resume->project_file);
            if (project->load(resume_fspath)) {
                // Update project dir for crash handler and logs.
                set_crash_project_dir(
                    util::path_to_utf8(resume_fspath.parent_path()));
                if (!crash_resume->item_uuid.empty()) {
                    pending_resume = PendingResume{
                        crash_resume->item_uuid,
                        crash_resume->position_sec,
                        std::chrono::steady_clock::now() + std::chrono::seconds{3},
                        0
                    };
                    Logger::info("Crash-resume: will play item '{}' at {:.1f}s once audio loads.",
                                 crash_resume->item_uuid, crash_resume->position_sec);
                }
            } else {
                Logger::warn("Crash-resume: failed to load '{}'", crash_resume->project_file);
            }
        } else {
            Logger::warn("Crash-resume: project file no longer exists: '{}'",
                         crash_resume->project_file);
        }
    }

    // Heartbeat loop. Every 30 s we tick a debug line so operators can confirm
    // the process is alive over long sessions. SIGINT/SIGTERM flips g_running.
    using clock = std::chrono::steady_clock;
    const auto program_start = clock::now();
    bool crash_guard_reset   = false;
    auto last_heartbeat   = clock::now();
    auto last_resume_snap = clock::now();
    while (g_running.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const auto now = clock::now();

        // Once we've been up long enough to be considered "healthy", clear the
        // consecutive-crash counter so isolated crashes over a long session
        // don't accumulate toward the auto-restart give-up threshold.
        if (!crash_guard_reset &&
            std::chrono::duration_cast<std::chrono::seconds>(now - program_start).count()
                >= kCrashGuardHealthySec) {
            reset_crash_restart_guard();
            crash_guard_reset = true;
        }

        // ---- crash-resume: play item once audio has fully loaded ------------
        if (pending_resume) {
            const bool audio_ready = !project->audio_loading();
            if (audio_ready && now >= pending_resume->retry_after) {
                Logger::info("Crash-resume: playing item '{}'", pending_resume->item_uuid);
                if (project->play_item(pending_resume->item_uuid)) {
                    // Seek to the saved position (best-effort — item may be
                    // shorter than the saved position if the file changed).
                    if (auto cue_id = project->item_to_cue_id(pending_resume->item_uuid)) {
                        if (auto* pi = engine->find_cue(*cue_id)) {
                            if (pending_resume->position_sec > 1.0)
                                pi->seek_seconds(pending_resume->position_sec);
                        }
                    }
                }
                pending_resume.reset();
            } else if (!audio_ready) {
                ++pending_resume->attempts;
                if (pending_resume->attempts == 1)
                    Logger::debug("Crash-resume: waiting for audio load...");
                // Give up after 2 minutes (600 × 200 ms ticks) to avoid
                // hanging forever if audio loading stalls.
                if (pending_resume->attempts > 600) {
                    Logger::warn("Crash-resume: audio load timed out, giving up.");
                    pending_resume.reset();
                }
            }
        }

        // ---- update crash-handler resume state every ~2 s ------------------
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                now - last_resume_snap).count() >= 2000) {
            const auto snap = project->current_playback_snapshot();
            if (!snap.project_file.empty()) {
                set_crash_project_dir(util::path_to_utf8(
                    util::utf8_to_path(snap.project_file).parent_path()));
                update_crash_resume_state(snap.project_file,
                                          snap.item_uuid,
                                          snap.position_sec);
            }
            last_resume_snap = now;
        }

        if (std::chrono::duration_cast<std::chrono::seconds>(
                now - last_heartbeat).count() >= 30) {
            Logger::debug("heartbeat — server running");
            last_heartbeat = now;
        }
    }

    Logger::raw("");
    Logger::info("Shutdown signal received — stopping cleanly.");
    // A clean exit is not a crash — clear the consecutive-crash counter so the
    // next launch starts fresh.
    reset_crash_restart_guard();
    if (beacon) beacon->stop();
    beacon.reset();
    // In this order: the project's threads (sequencer, event lanes, fades)
    // report through callbacks that capture the control server, so they must
    // be gone before it is. Stopped first, it ignores anything still reported.
    server->stop();
    project->stop_background_work();
    server.reset();
    backup->stop();
    backup.reset();
    project.reset();
    engine->stop();
    engine.reset();
    if (!opts.pidfile.empty()) {
        std::error_code ec;
        std::filesystem::remove(opts.pidfile, ec);
    }
    Logger::success("Bye.");
    return 0;
}

// `--silent` trades the console for a tray icon (tray.hpp), which on macOS and
// Linux has to own the main thread, so the decision is made here, before
// anything else, and the server proper runs inside tray::run. --help still
// prints to the terminal it was asked from.
int main(int argc, char** argv) {
    bool silent = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a{argv[i]};
        if (a == "--help" || a == "-h") return server_main(argc, argv);
        if (a == "--silent") silent = true;
    }
    if (!silent) return server_main(argc, argv);

    liveplay::tray::Options tray_opts;
    tray_opts.on_stop = [] { g_running.store(false); };
    return liveplay::tray::run(std::move(tray_opts),
                               [argc, argv] { return server_main(argc, argv); });
}
