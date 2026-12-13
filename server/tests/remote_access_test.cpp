// ============================================================================
// remote_access_test.cpp - standalone assertions for the phone remote store.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed. Pinned here:
//   * remote access starts OFF and refuses pairing until switched on;
//   * the PIN is 6-10 digits, random when first switched on;
//   * wrong PINs block an address after 5 tries, the block doubles and is
//     capped, success clears it, and a budget across all addresses pauses
//     pairing for everyone (the brake that still works behind a proxy);
//   * a device token is accepted only while remote access is on, only with
//     its own secret, not after revoke, not after 90 idle days;
//   * the file survives a reload, holds no device secret, is owner-only;
//   * the Host allow-list, client-address resolution and origin helpers;
//   * the tunnel: which requests came through it, its host name, and one-time
//     hand-over codes (once, two minutes, hash only, their own throttle).
// ============================================================================
#include "liveplay/core/remote_access.hpp"

#include <sodium.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#if !defined(_WIN32)
#  include <sys/stat.h>
#endif

namespace fs = std::filesystem;
using namespace liveplay::core;
using namespace std::chrono_literals;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what,
                detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

using TP = PinThrottle::TimePoint;
static const TP T0 = TP{} + 1000h;   // an arbitrary fake "now"
static constexpr std::int64_t U0 = 1'800'000'000;   // fake unix seconds

static void test_off_by_default() {
    std::puts("-- off by default");
    RemoteAccess ra;
    check("a new store is off", !ra.enabled());
    check("a new store has no PIN", ra.pin().empty());
    auto r = ra.pair("123456", "Phone", "10.0.0.5", T0, U0);
    check("pairing is refused while off", r.status == RemoteAccess::PairStatus::Disabled);
    check("no token handed out while off", r.token.empty());
}

static void test_pin_rules() {
    std::puts("-- PIN rules");
    check("6 digits valid", RemoteAccess::valid_pin("012345"));
    check("10 digits valid", RemoteAccess::valid_pin("0123456789"));
    check("5 digits invalid", !RemoteAccess::valid_pin("12345"));
    check("11 digits invalid", !RemoteAccess::valid_pin("01234567890"));
    check("letters invalid", !RemoteAccess::valid_pin("12345a"));
    check("empty invalid", !RemoteAccess::valid_pin(""));

    RemoteAccess ra;
    check("switching on succeeds", ra.set_enabled(true) == RemoteAccess::Result::Ok);
    const std::string pin = ra.pin();
    check("switching on mints a 6-digit PIN", pin.size() == 6 && RemoteAccess::valid_pin(pin), pin);
    ra.set_enabled(false);
    check("switching off keeps the PIN", ra.pin() == pin);
    check("a bad PIN is refused", ra.set_pin("12") == RemoteAccess::Result::BadPin);
    check("a bad PIN does not replace the old one", ra.pin() == pin);
    check("a custom PIN is taken", ra.set_pin("98765432") == RemoteAccess::Result::Ok && ra.pin() == "98765432");
    ra.rotate_pin();
    check("rotate keeps the length and changes the PIN",
          ra.pin().size() == 8 && ra.pin() != "98765432", ra.pin());

    bool all_valid = true, any_differs = false;
    const std::string first = RemoteAccess::make_pin();
    for (int i = 0; i < 50; ++i) {
        const std::string p = RemoteAccess::make_pin();
        all_valid = all_valid && RemoteAccess::valid_pin(p);
        any_differs = any_differs || p != first;
    }
    check("make_pin yields valid PINs", all_valid);
    check("make_pin is not constant", any_differs);
}

static void test_lockout_per_address() {
    std::puts("-- lockout per address");
    RemoteAccess ra;
    ra.set_enabled(true);
    ra.set_pin("246810");
    const std::string ip = "192.168.1.20";

    for (int i = 0; i < 4; ++i) {
        auto r = ra.pair("000000", "x", ip, T0, U0);
        check("tries 1-4 are wrong, not blocked",
              r.status == RemoteAccess::PairStatus::WrongPin && r.retry_after == 0);
    }
    auto fifth = ra.pair("000000", "x", ip, T0, U0);
    check("the 5th wrong PIN reports a 60 s wait",
          fifth.status == RemoteAccess::PairStatus::WrongPin && fifth.retry_after >= 60 &&
          fifth.retry_after <= 61, std::to_string(fifth.retry_after));
    auto blocked = ra.pair("246810", "x", ip, T0 + 30s, U0);
    check("even the right PIN is refused while blocked",
          blocked.status == RemoteAccess::PairStatus::Locked && blocked.token.empty());
    auto other = ra.pair("000000", "x", "192.168.1.21", T0 + 30s, U0);
    check("another address is not blocked by it",
          other.status == RemoteAccess::PairStatus::WrongPin && other.retry_after == 0);

    // Second block doubles.
    for (int i = 0; i < 4; ++i) ra.pair("000000", "x", ip, T0 + 61s, U0);
    auto second = ra.pair("000000", "x", ip, T0 + 61s, U0);
    check("the second block is 120 s", second.retry_after >= 120 && second.retry_after <= 121,
          std::to_string(second.retry_after));

    auto ok = ra.pair("246810", "Jonas' phone", ip, T0 + 61s + 121s, U0);
    check("the right PIN after the block pairs", ok.status == RemoteAccess::PairStatus::Ok);
    auto after = ra.pair("000000", "x", ip, T0 + 61s + 122s, U0);
    check("success clears the address's history",
          after.status == RemoteAccess::PairStatus::WrongPin && after.retry_after == 0);
}

static void test_block_is_capped() {
    std::puts("-- block doubling is capped");
    PinThrottle::Limits l;
    l.global_failures = 1'000'000;   // isolate the per-address rule
    PinThrottle t{l};
    TP now = T0;
    int last = 0;
    for (int round = 0; round < 8; ++round) {
        for (int i = 0; i < 5; ++i) t.note_failure("a", now);
        last = t.retry_after("a", now);
        now += std::chrono::seconds{last + 1};
    }
    check("the block never exceeds 15 minutes", last <= 15 * 60 + 1, std::to_string(last));
    check("the block reaches the cap", last >= 15 * 60, std::to_string(last));
}

static void test_global_budget() {
    std::puts("-- global budget across addresses");
    RemoteAccess ra;
    ra.set_enabled(true);
    ra.set_pin("135790");
    // 20 wrong PINs from 20 different addresses (a proxy, or a spray).
    for (int i = 0; i < 20; ++i)
        ra.pair("000000", "x", "10.1.0." + std::to_string(i), T0 + std::chrono::seconds{i}, U0);
    auto fresh = ra.pair("135790", "x", "10.9.9.9", T0 + 30s, U0);
    check("pairing pauses for everyone after 20 failures in 10 min",
          fresh.status == RemoteAccess::PairStatus::Locked && fresh.retry_after > 500,
          std::to_string(fresh.retry_after));
    check("the desktop can see the pause", ra.pause_remaining(T0 + 30s) > 500);
    auto later = ra.pair("135790", "x", "10.9.9.9", T0 + 19s + 601s, U0);
    check("pairing resumes after the pause", later.status == RemoteAccess::PairStatus::Ok);

    // Spread out failures do not add up.
    RemoteAccess slow;
    slow.set_enabled(true);
    slow.set_pin("135790");
    for (int i = 0; i < 40; ++i)
        slow.pair("000000", "x", "10.2.0." + std::to_string(i), T0 + std::chrono::minutes{i}, U0);
    auto ok = slow.pair("135790", "x", "10.3.0.1", T0 + 41min, U0);
    check("a slow trickle (1/min) never trips the global pause",
          ok.status == RemoteAccess::PairStatus::Ok);

    RemoteAccess rot;
    rot.set_enabled(true);
    rot.set_pin("135790");
    for (int i = 0; i < 5; ++i) rot.pair("000000", "x", "10.0.0.1", T0, U0);
    rot.set_pin("555555");
    check("a new PIN clears old blocks",
          rot.pair("555555", "x", "10.0.0.1", T0, U0).status == RemoteAccess::PairStatus::Ok);
}

static void test_device_tokens() {
    std::puts("-- device tokens");
    RemoteAccess ra;
    ra.set_enabled(true);
    ra.set_pin("112233");
    auto a = ra.pair("112233", "  Phone\x01 A  ", "10.0.0.2", T0, U0);
    check("pairing succeeds", a.status == RemoteAccess::PairStatus::Ok);
    check("the token says what it is", a.token.rfind("lpd1_", 0) == 0, a.token);
    check("the device name is cleaned", a.device.name == "Phone A", a.device.name);
    check("the token verifies", ra.verify(a.token, U0 + 10).has_value());
    check("the device is active", ra.device_active(a.device.id));

    std::string forged = a.token;
    forged.back() = forged.back() == 'A' ? 'B' : 'A';
    check("a changed secret is refused", !ra.verify(forged, U0).has_value());
    check("garbage is refused", !ra.verify("lpd1_nope", U0).has_value());
    check("an API-token-shaped string is refused", !ra.verify("lpk1_abc.def", U0).has_value());

    auto b = ra.pair("112233", "", "10.0.0.3", T0, U0);
    check("an empty name becomes 'Phone'", b.device.name == "Phone");
    check("two devices are listed", ra.devices().size() == 2);

    ra.set_enabled(false);
    check("tokens are refused while remote access is off", !ra.verify(a.token, U0).has_value());
    check("devices are inactive while off", !ra.device_active(a.device.id));
    ra.set_enabled(true);
    check("…and accepted again when it is back on", ra.verify(a.token, U0 + 20).has_value());

    check("revoke one", ra.revoke(a.device.id));
    check("the revoked token is refused", !ra.verify(a.token, U0).has_value());
    check("the other still works", ra.verify(b.token, U0 + 20).has_value());
    check("revoking an unknown id says so", !ra.revoke("doesnotexist"));
    check("revoke all removes the rest", ra.revoke_all() == 1 && ra.devices().empty());
    check("…and its token is refused", !ra.verify(b.token, U0).has_value());

    auto c = ra.pair("112233", "Idle", "10.0.0.4", T0, U0);
    check("used within 90 days: accepted", ra.verify(c.token, U0 + kDeviceIdleSeconds - 5).has_value());
    check("unused for over 90 days: refused",
          !ra.verify(c.token, U0 + 2 * kDeviceIdleSeconds).has_value());
    check("an expired device is forgotten", ra.devices().empty());
}

static void test_persistence() {
    std::puts("-- persistence");
    const fs::path dir  = fs::temp_directory_path() / ("lp-remote-test-" + std::to_string(randombytes_random()));
    const fs::path file = dir / "remote-access.json";
    fs::remove_all(dir);

    std::string token, pin;
    {
        RemoteAccess ra;
        ra.set_path(file);
        check("load of a missing file is fine", ra.load());
        ra.set_enabled(true);
        pin = ra.pin();
        ra.set_allowed_hosts({"Show.Example.org:8443", "show.example.org", ""});
        token = ra.pair(pin, "Tablet", "10.0.0.9", T0, U0).token;
    }
    {
        RemoteAccess ra;
        ra.set_path(file);
        check("reload succeeds", ra.load());
        check("on/off survives", ra.enabled());
        check("the PIN survives", ra.pin() == pin);
        check("allowed hosts are normalised and deduplicated",
              ra.allowed_hosts().size() == 1 && ra.allowed_hosts()[0] == "show.example.org");
        check("a paired device survives a restart", ra.verify(token, U0 + 60).has_value());
    }
    std::ifstream in{file};
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    const std::string secret = token.substr(token.find('.') + 1);
    check("the file never holds a device secret", text.find(secret) == std::string::npos);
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
    {
        std::ofstream half{file, std::ios::trunc};
        half << R"({"enabled": true, "pin": "12"})";
    }
    RemoteAccess ra2;
    ra2.set_path(file);
    ra2.load();
    check("never on without a valid PIN", !ra2.enabled());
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

static void test_client_key_and_origins() {
    std::puts("-- client address and origins");
    check("peer address by default", client_key("10.0.0.7", "1.2.3.4", false) == "10.0.0.7");
    check("XFF ignored from a non-loopback peer", client_key("10.0.0.7", "1.2.3.4", true) == "10.0.0.7");
    check("XFF used from a trusted local proxy",
          client_key("127.0.0.1", "9.9.9.9, 1.2.3.4", true) == "1.2.3.4");
    check("empty XFF falls back to the peer", client_key("127.0.0.1", " ", true) == "127.0.0.1");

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
    check("an IP is refused as a tunnel host", ra.set_tunnel_host("203.0.113.9") != RemoteAccess::Result::Ok);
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

static void test_handover() {
    std::puts("-- hand-over codes");
    RemoteAccess off;
    check("no code while off", !off.issue_handover("Phone", T0).has_value());

    RemoteAccess ra;
    ra.set_enabled(true);
    ra.set_tunnel_host("show.example.org");
    auto h = ra.issue_handover("Safari on iPhone", T0);
    check("a code is issued while on", h.has_value());
    if (!h) return;
    check("it says what it is", h->code.rfind("lph1_", 0) == 0);
    check("it is long (32 random bytes)", h->code.size() >= 5 + 43);
    check("it lasts two minutes", h->expires_in == 120);
    const std::string file = ra.to_json().dump();
    check("the code is not in the saved state", file.find(h->code) == std::string::npos &&
          file.find(h->code.substr(5)) == std::string::npos);

    auto r = ra.redeem(h->code, "", "198.51.100.7", T0 + 10s, U0);
    check("a fresh code redeems", r.status == RemoteAccess::PairStatus::Ok);
    check("…for a device token", r.token.rfind("lpd1_", 0) == 0);
    check("…named after the device that asked", r.device.name == "Safari on iPhone");
    check("…marked away", r.device.away);
    check("the token works", ra.verify(r.token, U0 + 60).has_value());
    auto again = ra.redeem(h->code, "", "198.51.100.7", T0 + 11s, U0);
    check("a code works once", again.status == RemoteAccess::PairStatus::WrongPin && again.token.empty());

    auto h2 = ra.issue_handover("", T0);
    auto late = ra.redeem(h2->code, "", "198.51.100.8", T0 + 121s, U0);
    check("an expired code is refused", late.status == RemoteAccess::PairStatus::WrongPin);

    auto h3 = ra.issue_handover("", T0);
    auto named = ra.redeem(h3->code, "Pixel", "198.51.100.9", T0 + 5s, U0);
    check("the redeeming browser's name wins", named.status == RemoteAccess::PairStatus::Ok &&
          named.device.name == "Pixel");

    auto h4 = ra.issue_handover("", T0);
    ra.set_tunnel_host("other.example.org");
    check("a new tunnel address voids outstanding codes",
          ra.redeem(h4->code, "", "198.51.100.10", T0 + 5s, U0).status == RemoteAccess::PairStatus::WrongPin);

    auto h5 = ra.issue_handover("", T0);
    ra.set_enabled(false);
    ra.set_enabled(true);
    check("switching off voids outstanding codes",
          ra.redeem(h5->code, "", "198.51.100.11", T0 + 5s, U0).status == RemoteAccess::PairStatus::WrongPin);

    // Own throttle: five bad codes block that address, and the PIN door for
    // everyone else is untouched.
    for (int i = 0; i < 5; ++i) ra.redeem("lph1_nonsense", "", "203.0.113.50", T0 + 20s, U0);
    auto blocked = ra.redeem("lph1_nonsense", "", "203.0.113.50", T0 + 21s, U0);
    check("bad codes block that address", blocked.status == RemoteAccess::PairStatus::Locked &&
          blocked.retry_after > 0);
    auto h6 = ra.issue_handover("", T0 + 21s);
    check("another address still redeems",
          ra.redeem(h6->code, "", "203.0.113.51", T0 + 22s, U0).status == RemoteAccess::PairStatus::Ok);
    auto pin_ok = ra.pair(ra.pin(), "Laptop", "192.168.1.40", T0 + 22s, U0);
    check("PIN pairing is not slowed by bad codes", pin_ok.status == RemoteAccess::PairStatus::Ok);
    check("a PIN pairing is not away", !pin_ok.device.away);

    std::size_t issued = 0;
    for (std::size_t i = 0; i < kMaxHandovers + 5; ++i) if (ra.issue_handover("", T0 + 30s)) ++issued;
    check("issuing past the bound keeps working (oldest dropped)", issued == kMaxHandovers + 5);
}

static void test_tunnel_persistence() {
    std::puts("-- tunnel state on disk");
    const fs::path dir = fs::temp_directory_path() / ("lp-remote-tunnel-test-" + std::to_string(randombytes_random()));
    fs::remove_all(dir);
    const fs::path file = dir / "remote-access.json";
    std::string token;
    {
        RemoteAccess ra;
        ra.set_path(file);
        ra.set_enabled(true);
        ra.set_tunnel_host("show.example.org");
        auto h = ra.issue_handover("Phone", T0);
        token = ra.redeem(h->code, "", "198.51.100.7", T0, U0).token;
    }
    RemoteAccess back;
    back.set_path(file);
    check("reloads", back.load());
    check("the tunnel host survives a restart", back.tunnel_host() == "show.example.org");
    const auto devs = back.devices();
    check("the away flag survives a restart", devs.size() == 1 && devs[0].away);
    check("an away device stays paired after a restart", back.verify(token, U0 + 3 * 24 * 3600).has_value());
    fs::remove_all(dir);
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
    if (sodium_init() < 0) { std::puts("FAIL  sodium_init"); return 1; }
    test_off_by_default();
    test_pin_rules();
    test_lockout_per_address();
    test_block_is_capped();
    test_global_budget();
    test_device_tokens();
    test_persistence();
    test_hosts();
    test_client_key_and_origins();
    test_tunnel_requests();
    test_handover();
    test_tunnel_persistence();
    test_decode_url_path();
    std::printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
