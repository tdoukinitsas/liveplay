// ============================================================================
// remote_access.hpp — phone remote: on/off, pairing PIN, paired devices
// ============================================================================
// The server can hand its own renderer to a phone or tablet on the venue
// network (the desktop app passes --web-root). This store decides whether it
// does, and who may drive the rig from a browser while it does.
//
// The model, in one paragraph. Remote access is OFF until somebody at this
// machine (or an administrator) turns it on. While it is on, a browser that is
// not on this machine must PAIR before it may control anything: it sends the
// PIN shown on the desktop and gets back a device token, which it presents
// like any other bearer credential. The PIN is never part of a URL or a QR
// code. Wrong PINs are throttled per address, with a doubling block, AND
// across all addresses with one budget — the per-address brake alone is
// worthless behind a proxy, where every request has the same address.
//
// What it is not: a perimeter for clients that are not browsers. Companion,
// scripts and the desktop app keep the posture the server already has (open
// until accounts are turned on). The gate keys on a web Origin because that is
// the one thing a browser cannot leave off and a native client never sends.
// See ControlServer for where it is enforced.
//
// Away from the venue (Cloudflare Tunnel). The desktop can run cloudflared,
// which relays requests from the internet to this server from loopback. Those
// requests are told apart by the headers Cloudflare's edge always sets
// (Cf-Connecting-Ip) or by the tunnel's host name, and EVERY one of them needs
// a device token or an account — browser or not, because on the internet
// "not a browser" is no reason to trust anybody. The PIN is not accepted
// through the tunnel. A device gets onto the tunnel's address with a one-time
// hand-over code instead: issued to a device already paired on the venue
// network, or shown as a QR code on this computer. A code is 32 random bytes,
// kept only as a hash and only in memory, valid once and for two minutes. What
// it buys lasts like any pairing (kDeviceIdleSeconds).
//
// Storage: `remote-access.json` in the server data directory, owner-only on
// POSIX, written atomically. The PIN is kept as typed because it is shown on
// the desktop again and again; a hash of a 6-digit number protects nothing.
// Device secrets are 32 random bytes and stored only as a BLAKE2b hash, the
// same trade the API tokens make.
//
// Pure logic: no Crow, no sockets. Every time-dependent call takes `now`, so
// the tests drive a fake clock. Thread-safe; one mutex, never held while
// calling out.
// ============================================================================
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace liveplay::core {

// What a paired device token starts with. Recognisable on sight, like lpk1_.
inline constexpr std::string_view kDeviceTokenPrefix = "lpd1_";

// PIN length bounds. Six by default: one in a million per guess, and the
// throttle below caps guesses at a few thousand a day.
inline constexpr std::size_t kPinDefaultLength = 6;
inline constexpr std::size_t kPinMinLength     = 6;
inline constexpr std::size_t kPinMaxLength     = 10;

// A device nobody has used for this long is signed out. Long enough for a
// touring season, short enough that a phone lost in a venue stops working.
inline constexpr std::int64_t kDeviceIdleSeconds = 90LL * 24 * 60 * 60;

// One-time hand-over codes for the tunnel address.
inline constexpr std::string_view kHandoverPrefix  = "lph1_";
inline constexpr int              kHandoverSeconds = 120;
inline constexpr std::size_t      kMaxHandovers    = 16;   // outstanding at once

// ---------------------------------------------------------------------------
// Throttle for wrong PINs. Separate from RemoteAccess so it can be tested on
// its own and reused.
// ---------------------------------------------------------------------------
class PinThrottle {
public:
    using Clock     = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    struct Limits {
        int                  failures_before_block = 5;    // per address
        std::chrono::seconds first_block{60};               // then doubled
        std::chrono::seconds max_block{15 * 60};
        int                  global_failures = 20;          // any address…
        std::chrono::seconds global_window{10 * 60};        // …within this window
        std::chrono::seconds global_pause{10 * 60};         // pauses pairing for all
        std::size_t          max_tracked = 4096;            // bound on the table
    };

    PinThrottle() = default;
    explicit PinThrottle(Limits l) : limits_(l) {}

    // Seconds this key must wait before it may try (0 = may try now). The
    // larger of its own block and the global pause.
    int  retry_after(const std::string& key, TimePoint now) const;
    void note_failure(const std::string& key, TimePoint now);
    void note_success(const std::string& key);
    // Seconds left on the global pause, 0 if none. Shown on the desktop.
    int  global_pause_remaining(TimePoint now) const;
    void clear();

private:
    struct Entry {
        int       failures = 0;   // since the last block
        int       blocks   = 0;   // how many blocks so far (for the doubling)
        TimePoint blocked_until{};
    };
    Limits                                 limits_{};
    std::unordered_map<std::string, Entry> entries_;
    std::vector<TimePoint>                 recent_;      // global window
    TimePoint                              paused_until_{};
};

// ---------------------------------------------------------------------------
// Request classification helpers (pure; unit-tested)
// ---------------------------------------------------------------------------

// The host part of a Host header, lower-cased, without port, brackets or a
// trailing dot. "" for a malformed header.
std::string host_without_port(std::string_view host_header);
bool        is_ip_literal(std::string_view host);       // v4 dotted quad or v6
bool        is_loopback_ip(std::string_view ip);          // 127/8, ::1, ::ffff:127.x
bool        is_loopback_host(std::string_view host);     // localhost, 127/8, ::1

// May a request with this Host header be served? IP literals always (DNS
// rebinding needs a name the attacker controls), localhost, this machine's
// own names, and the operator's extra names (for a reverse proxy). An empty
// header is allowed: HTTP/1.0 clients send none, and a browser always does.
bool host_allowed(std::string_view host_header,
                  const std::vector<std::string>& machine_names,
                  const std::vector<std::string>& extra_hosts);

// The address a request is throttled under. The peer address, unless the
// operator says a proxy on this machine sits in front (trust_proxy) and the
// peer is loopback: then the right-most X-Forwarded-For entry, which is the
// one that proxy wrote.
std::string client_key(std::string_view peer_ip, std::string_view x_forwarded_for,
                       bool trust_proxy);

// An Origin that only a web page sends. "null" and file:// are what the
// desktop app's own pages send, so they are not counted as a browser here.
bool is_web_origin(std::string_view origin);

// This computer's own names (its hostname, and the short form when the
// hostname carries a domain), for host_allowed().
std::vector<std::string> machine_names();

// Is the Origin the page this server served (same scheme-less host:port as
// the Host header)? Used so a pinned corsOrigin does not lock out phones.
bool is_same_origin(std::string_view origin, std::string_view host_header);

// Did this request come through the Cloudflare tunnel? Cloudflare's edge sets
// Cf-Connecting-Ip (and Cf-Ray) on every request it relays and a client cannot
// remove them; the Host is the tunnel's own name unless cloudflared rewrites
// it. Either is enough. A LAN client that fakes the header only makes its own
// request stricter.
bool is_tunnel_request(std::string_view cf_connecting_ip, std::string_view cf_ray,
                       std::string_view host_header, std::string_view tunnel_host);

// A URL path with its %XX escapes decoded, for the web UI's file server. A
// proxy on the way (Cloudflare, for one) may send the `@` in a file name as
// %40. Refuses (nullopt) a malformed escape and an escaped '/', '\', '%' or
// NUL: those spell a different path than the one shown, never a file name.
std::optional<std::string> decode_url_path(std::string_view path);

// ---------------------------------------------------------------------------
// The store
// ---------------------------------------------------------------------------
class RemoteAccess {
public:
    using Clock     = PinThrottle::Clock;
    using TimePoint = PinThrottle::TimePoint;

    struct Device {
        std::string  id;
        std::string  name;
        std::int64_t created_at   = 0;   // unix seconds
        std::int64_t last_used_at = 0;   // unix seconds
        bool         away         = false; // paired by a hand-over code (tunnel)
    };

    enum class PairStatus { Ok, Disabled, WrongPin, Locked };
    struct PairResult {
        PairStatus  status = PairStatus::WrongPin;
        int         retry_after = 0;     // seconds, for Locked
        std::string token;               // the one and only copy, for Ok
        Device      device;
    };

    enum class Result { Ok, BadPin, IoError };

    RemoteAccess() = default;
    explicit RemoteAccess(PinThrottle::Limits limits) : throttle_(limits) {}

    // Load from (and later save to) this file. A missing file is the default
    // state (off, no PIN, no devices). A corrupt one is moved aside and the
    // store starts OFF — the fail-safe direction.
    void set_path(std::filesystem::path p);
    bool load();

    bool        enabled() const;
    // Turning it on mints a PIN if there is none. Turning it off keeps the
    // PIN and the devices (they are refused while off, not forgotten).
    Result      set_enabled(bool on);
    std::string pin() const;
    Result      set_pin(const std::string& pin);   // 6–10 digits
    Result      rotate_pin();

    bool                     trust_proxy() const;
    Result                   set_trust_proxy(bool on);
    std::vector<std::string> allowed_hosts() const;
    Result                   set_allowed_hosts(std::vector<std::string> hosts);

    // The public host name of the Cloudflare tunnel, while one runs ("" when
    // none). Answered to like an allowed host, and where hand-over links
    // point. Changing it voids outstanding hand-over codes.
    std::string              tunnel_host() const;
    Result                   set_tunnel_host(const std::string& host);
    // allowed_hosts() plus the tunnel host: every name host_allowed() takes.
    std::vector<std::string> answer_hosts() const;

    // A one-time code for the tunnel address. `name_hint` names the device it
    // makes when the redeeming browser gives no name (the device that asked
    // for it, when one did). nullopt while remote access is off.
    struct Handover { std::string code; int expires_in = 0; };
    std::optional<Handover> issue_handover(const std::string& name_hint, TimePoint now);
    // Trade a hand-over code for a device token. WrongPin means "no such code
    // (any more)"; its own throttle, so garbage codes from the internet cannot
    // use up the budget that protects PIN pairing on the venue network.
    PairResult redeem(const std::string& code, const std::string& device_name,
                      const std::string& key, TimePoint now, std::int64_t now_unix);

    // Try a PIN. `key` is client_key(); `now_unix` stamps the device.
    PairResult pair(const std::string& pin, const std::string& device_name,
                    const std::string& key, TimePoint now, std::int64_t now_unix);

    // The device a token belongs to, if remote access is on and the token is
    // valid, unrevoked and not idle-expired. Records use (written at most
    // hourly).
    std::optional<Device> verify(std::string_view token, std::int64_t now_unix);
    // Cheap check for an already-verified socket, run on every broadcast tick.
    bool device_active(const std::string& id) const;

    std::vector<Device> devices() const;
    bool                revoke(const std::string& id);
    std::size_t         revoke_all();

    int  pause_remaining(TimePoint now) const;

    nlohmann::json to_json() const;   // for save(): includes the PIN and hashes
    static bool    valid_pin(const std::string& pin);
    static std::string make_pin(std::size_t length = kPinDefaultLength);

private:
    struct Record {
        Device      device;
        std::string hash;          // base64 BLAKE2b of the secret
        std::int64_t saved_use = 0;
    };
    struct PendingHandover {
        std::string hash;
        TimePoint   expires;
        std::string name_hint;
    };
    PairResult make_device_locked(const std::string& name, std::int64_t now_unix, bool away);
    bool save_locked() const;
    nlohmann::json to_json_locked() const;
    void from_json_locked(const nlohmann::json& j);

    mutable std::mutex       mutex_;
    std::filesystem::path    path_;
    bool                     enabled_ = false;
    std::string              pin_;
    bool                     trust_proxy_ = false;
    std::vector<std::string> allowed_hosts_;
    std::vector<Record>      devices_;
    PinThrottle              throttle_;
    std::string              tunnel_host_;
    std::vector<PendingHandover> handovers_;     // memory only, never saved
    PinThrottle              redeem_throttle_;
};

} // namespace liveplay::core
