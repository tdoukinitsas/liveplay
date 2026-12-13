// ============================================================================
// remote_access.hpp — phone remote: on/off, host names, the tunnel's name
// ============================================================================
// The server can hand its own renderer to a phone or tablet on the venue
// network (the desktop app passes --web-root). This store decides whether it
// does.
//
// The model, in one paragraph. Remote access is OFF until somebody at this
// machine (or an administrator) turns it on. While it is off, a browser that
// is not on this machine gets nothing but the sign-in page's public routes.
// While it is on, a browser on the venue network may drive the rig the way a
// client on the network always could — with accounts off, without signing in;
// with accounts on, after signing in. The Host allow-list (below) still keeps
// out pages that reach the server through a name it does not answer to (DNS
// rebinding), and a browser on the network never reaches the administrator's
// routes while accounts are off.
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
// (Cf-Connecting-Ip) or by the tunnel's host name. They are served ONLY while
// accounts are on, and every one of them needs an account — browser or not,
// because on the internet "not a browser" is no reason to trust anybody. With
// accounts off the tunnel answers the sign-in page and its public routes and
// nothing else, so the page can say why.
//
// Storage: `remote-access.json` in the server data directory, owner-only on
// POSIX, written atomically. Older files may carry a PIN and paired devices
// from before; they are ignored and dropped on the next save.
//
// Pure logic: no Crow, no sockets. Thread-safe; one mutex, never held while
// calling out.
// ============================================================================
#pragma once

#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liveplay::core {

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

// The key a failed sign-in is throttled under. The peer address — unless the
// peer is this machine and Cloudflare's edge named the client
// (Cf-Connecting-Ip): everything through the tunnel arrives from loopback, and
// one key for the whole internet would let a stranger lock out this desk's
// own sign-in. Only loopback is believed, so a device on the network cannot
// pick a fresh key per guess by making up the header.
std::string throttle_key(std::string_view peer_ip, std::string_view cf_connecting_ip);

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
    enum class Result { Ok, BadValue, IoError };

    RemoteAccess() = default;

    // Load from (and later save to) this file. A missing file is the default
    // state (off). A corrupt one is moved aside and the store starts OFF —
    // the fail-safe direction.
    void set_path(std::filesystem::path p);
    bool load();

    bool   enabled() const;
    Result set_enabled(bool on);

    std::vector<std::string> allowed_hosts() const;
    Result                   set_allowed_hosts(std::vector<std::string> hosts);

    // The public host name of the Cloudflare tunnel, while one runs ("" when
    // none). Answered to like an allowed host. BadValue for an IP address or
    // a malformed name: a tunnel always has a name.
    std::string              tunnel_host() const;
    Result                   set_tunnel_host(const std::string& host);
    // allowed_hosts() plus the tunnel host: every name host_allowed() takes.
    std::vector<std::string> answer_hosts() const;

    nlohmann::json to_json() const;   // what save() writes

private:
    bool save_locked() const;
    nlohmann::json to_json_locked() const;
    void from_json_locked(const nlohmann::json& j);

    mutable std::mutex       mutex_;
    std::filesystem::path    path_;
    bool                     enabled_ = false;
    std::vector<std::string> allowed_hosts_;
    std::string              tunnel_host_;
};

} // namespace liveplay::core
