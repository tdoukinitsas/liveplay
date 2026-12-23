// ============================================================================
// remote_access_test.cpp - standalone assertions for the phone remote store.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed. Pinned here:
//   * remote access starts OFF, and switching it on needs nothing else;
//   * the file survives a reload, is owner-only, starts OFF when corrupt, and
//     a file from before (PIN, paired devices) loads without them;
//   * the Host allow-list, the sign-in throttle key and origin helpers;
//   * the tunnel: which requests came through it and its host name;
//   * web UI paths with %XX escapes.
// ============================================================================
#include "liveplay/core/remote_access.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#if !defined(_WIN32)
#  include <sys/stat.h>
#endif

namespace fs = std::filesystem;
using namespace liveplay::core;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what,
                detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

static fs::path fresh_dir(const char* stem) {
    std::random_device rd;
    const fs::path dir = fs::temp_directory_path() / (std::string{stem} + std::to_string(rd()));
    fs::remove_all(dir);
    return dir;
}

static void test_off_by_default() {
    std::puts("-- off by default");
    RemoteAccess ra;
    check("a new store is off", !ra.enabled());
    check("switching on works without anything else", ra.set_enabled(true) == RemoteAccess::Result::Ok &&
          ra.enabled());
    check("switching off again", ra.set_enabled(false) == RemoteAccess::Result::Ok && !ra.enabled());
    const auto j = ra.to_json();
    check("nothing secret in the state", !j.contains("pin") && !j.contains("devices"));
}

static void test_persistence() {
    std::puts("-- persistence");
    const fs::path dir  = fresh_dir("lp-remote-test-");
    const fs::path file = dir / "remote-access.json";
    {
        RemoteAccess ra;
        ra.set_path(file);
        check("load of a missing file is fine", ra.load());
        ra.set_enabled(true);
        ra.set_allowed_hosts({"Show.Example.org:8443", "show.example.org", ""});
        ra.set_tunnel_host("show.example.org");
    }
    {
        RemoteAccess ra;
        ra.set_path(file);
        check("reload succeeds", ra.load());
        check("on/off survives", ra.enabled());
        check("allowed hosts are normalised and deduplicated",
              ra.allowed_hosts().size() == 1 && ra.allowed_hosts()[0] == "show.example.org");
        check("the tunnel host survives a restart", ra.tunnel_host() == "show.example.org");
    }
#if !defined(_WIN32)
    struct stat st{};
    ::stat(file.c_str(), &st);
    check("the file is owner read/write only", (st.st_mode & 0777) == 0600);
#endif
    {
        std::ofstream bad{file, std::ios::trunc};
        bad << "{ not json";
    }
    RemoteAccess ra;
    ra.set_path(file);
    check("a corrupt file is reported", !ra.load());
    check("…and the store starts OFF", !ra.enabled());
    check("…and the bad file is kept aside", fs::exists(dir / "remote-access.json.corrupt"));

    // What the PIN version wrote. It keeps working, without the PIN.
    {
        std::ofstream old{file, std::ios::trunc};
        old << R"({"version": 1, "enabled": true, "pin": "123456", "trustProxy": true,
                   "allowedHosts": ["proxy.example"], "tunnelHost": "show.example.org",
                   "devices": [{"id": "ab", "name": "Phone", "hash": "xyz"}]})";
    }
    RemoteAccess old;
    old.set_path(file);
    check("a file from the PIN version loads", old.load());
    check("…on stays on", old.enabled());
    check("…hosts and tunnel kept", old.allowed_hosts() == std::vector<std::string>{"proxy.example"} &&
          old.tunnel_host() == "show.example.org");
    old.set_enabled(true);   // any save
    std::string text;
    {
        // Closed again before the folder goes: Windows won't delete an open file.
        std::ifstream in{file};
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    check("…and the next save drops the PIN and the devices",
          text.find("123456") == std::string::npos && text.find("devices") == std::string::npos &&
          text.find("trustProxy") == std::string::npos);
    {
        std::ofstream odd{file, std::ios::trunc};
        odd << R"({"enabled": "yes", "tunnelHost": 7})";
    }
    RemoteAccess odd;
    odd.set_path(file);
    check("wrong types load as off", odd.load() && !odd.enabled() && odd.tunnel_host().empty());
    fs::remove_all(dir);
}

static void test_hosts() {
    std::puts("-- Host allow-list");
    const std::vector<std::string> machine{"Studio-Mac"};
    const std::vector<std::string> extra{"liveplay.example.org"};
    check("IPv4 literal with port", host_allowed("192.168.1.10:4480", machine, extra));
    check("IPv6 literal", host_allowed("[fe80::1]:4480", machine, extra));
    check("localhost", host_allowed("localhost:4480", machine, extra));
    check("machine name, any case", host_allowed("studio-mac:4480", machine, extra));
    check("machine name .local", host_allowed("Studio-Mac.local", machine, extra));
    check("configured proxy name", host_allowed("LivePlay.Example.org", machine, extra));
    check("trailing dot", host_allowed("liveplay.example.org.:443", machine, extra));
    check("missing Host (HTTP/1.0)", host_allowed("", machine, extra));
    check("a foreign name is refused (DNS rebinding)", !host_allowed("evil.example.com", machine, extra));
    check("a look-alike suffix is refused", !host_allowed("studio-mac.evil.com", machine, extra));
    check("a malformed bracket is refused", !host_allowed("[fe80::1", machine, extra));
    check("999.1.1.1 is a name, not an IP", !is_ip_literal("999.1.1.1"));
    const auto own = machine_names();
    check("this machine has a name", !own.empty() && !own[0].empty());
    check("this machine's own name is allowed",
          own.empty() || host_allowed(own[0] + ":4480", own, {}));

    check("host_without_port strips port", host_without_port("A.b:80") == "a.b");
    check("host_without_port v6", host_without_port("[::1]:4480") == "::1");
    check("loopback 127.0.0.1", is_loopback_ip("127.0.0.1"));
    check("loopback ::1", is_loopback_ip("::1"));
    check("loopback v4-mapped", is_loopback_ip("::ffff:127.0.0.1"));
    check("LAN is not loopback", !is_loopback_ip("192.168.1.2"));
    check("loopback host localhost:4480", is_loopback_host("localhost:4480"));
    check("loopback host [::1]", is_loopback_host("[::1]:4480"));
    check("LAN host not loopback", !is_loopback_host("10.0.0.1:4480"));
}

static void test_throttle_key_and_origins() {
    std::puts("-- sign-in throttle key and origins");
    check("the peer address by default", throttle_key("10.0.0.7", "") == "10.0.0.7");
    check("Cloudflare's client address from loopback (the tunnel)",
          throttle_key("127.0.0.1", "203.0.113.9") == "cf:203.0.113.9");
    check("…from ::1 as well", throttle_key("::1", "2001:DB8::1") == "cf:2001:db8::1");
    check("a made-up header from the network is ignored",
          throttle_key("192.168.1.50", "203.0.113.9") == "192.168.1.50");
    check("a blank header falls back to the peer", throttle_key("127.0.0.1", "  ") == "127.0.0.1");
    check("an absurd header falls back to the peer",
          throttle_key("127.0.0.1", std::string(200, 'x')) == "127.0.0.1");

    check("http origin is a web origin", is_web_origin("http://192.168.1.10:4480"));
    check("https origin is a web origin", is_web_origin("HTTPS://x.example"));
    check("'null' (desktop file page) is not", !is_web_origin("null"));
    check("file:// is not", !is_web_origin("file://"));
    check("absent is not", !is_web_origin(""));

    check("same origin", is_same_origin("http://192.168.1.10:4480", "192.168.1.10:4480"));
    check("same origin, default port", is_same_origin("https://show.example.org", "show.example.org:443"));
    check("different port is not same origin", !is_same_origin("http://192.168.1.10:3000", "192.168.1.10:4480"));
    check("different host is not same origin", !is_same_origin("http://evil.example", "192.168.1.10:4480"));
}

static void test_tunnel_requests() {
    std::puts("-- tunnel requests");
    check("Cf-Connecting-Ip marks the tunnel", is_tunnel_request("203.0.113.9", "", "127.0.0.1:4480", ""));
    check("Cf-Ray alone marks the tunnel", is_tunnel_request("", "8a1b2c3d4e-FRA", "", ""));
    check("the tunnel's Host marks it", is_tunnel_request("", "", "Show.Example.org", "show.example.org"));
    check("the tunnel's Host with a port", is_tunnel_request("", "", "show.example.org:443", "show.example.org"));
    check("a LAN request is not", !is_tunnel_request("", "", "192.168.1.10:4480", "show.example.org"));
    check("no tunnel host: a name is not", !is_tunnel_request("", "", "stage-pc.local", ""));
    check("blank headers are not", !is_tunnel_request("  ", " ", "", ""));

    RemoteAccess ra;
    ra.set_enabled(true);
    check("no tunnel host at first", ra.tunnel_host().empty());
    check("a name is taken", ra.set_tunnel_host("Abc-Def.trycloudflare.com") == RemoteAccess::Result::Ok);
    check("stored lower-case without port", ra.tunnel_host() == "abc-def.trycloudflare.com");
    check("an IP is refused as a tunnel host", ra.set_tunnel_host("203.0.113.9") == RemoteAccess::Result::BadValue);
    check("…and the old one kept", ra.tunnel_host() == "abc-def.trycloudflare.com");
    ra.set_allowed_hosts({"proxy.example"});
    const auto hosts = ra.answer_hosts();
    check("answer_hosts has the allowed hosts and the tunnel", hosts.size() == 2 &&
          hosts[0] == "proxy.example" && hosts[1] == "abc-def.trycloudflare.com");
    check("the tunnel host is answered to",
          host_allowed("abc-def.trycloudflare.com", {}, ra.answer_hosts()));
    check("cleared with an empty string", ra.set_tunnel_host("") == RemoteAccess::Result::Ok &&
          ra.tunnel_host().empty());
    check("cleared: no longer answered to",
          !host_allowed("abc-def.trycloudflare.com", {}, ra.answer_hosts()));
}

static void test_decode_url_path() {
    std::puts("-- web UI paths");
    check("a plain path is unchanged", decode_url_path("/_nuxt/entry.BZo2wH9k.css") == "/_nuxt/entry.BZo2wH9k.css");
    check("a raw @ is unchanged", decode_url_path("/assets/a@web.svg") == "/assets/a@web.svg");
    check("%40 is @", decode_url_path("/assets/a%40web.svg") == "/assets/a@web.svg");
    check("lower-case escapes", decode_url_path("/a%2db%2Ec") == "/a-b.c");
    check("an escaped slash is refused", !decode_url_path("/assets%2f..%2fsecret"));
    check("an escaped backslash is refused", !decode_url_path("/a%5Cb"));
    check("an escaped percent is refused", !decode_url_path("/a%25b"));
    check("an escaped NUL is refused", !decode_url_path("/a%00.svg"));
    check("a cut-off escape is refused", !decode_url_path("/a%4"));
    check("a trailing % is refused", !decode_url_path("/a%"));
    check("a non-hex escape is refused", !decode_url_path("/a%zz"));
    check("escaped dots stay dots (caller refuses ..)", decode_url_path("/%2e%2e/x") == "/../x");
}

int main() {
    test_off_by_default();
    test_persistence();
    test_hosts();
    test_throttle_key_and_origins();
    test_tunnel_requests();
    test_decode_url_path();
    std::printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
