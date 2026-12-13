// remote_access.cpp — see the header for the model.
#include "liveplay/core/remote_access.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <system_error>

#include <cstdlib>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace liveplay::core {

namespace fs = std::filesystem;
using json   = nlohmann::json;

namespace {

std::string lower(std::string_view s) {
    std::string out{s};
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t");
    if (b == std::string_view::npos) return {};
    const auto e = s.find_last_not_of(" \t");
    return std::string{s.substr(b, e - b + 1)};
}

bool is_ipv4(std::string_view s) {
    int parts = 0;
    std::size_t i = 0;
    while (i <= s.size()) {
        std::size_t j = i;
        while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) ++j;
        if (j == i || j - i > 3) return false;
        const int v = std::stoi(std::string{s.substr(i, j - i)});
        if (v > 255) return false;
        ++parts;
        if (j == s.size()) break;
        if (s[j] != '.') return false;
        i = j + 1;
        if (i == s.size()) return false;
    }
    return parts == 4;
}

bool is_ipv6(std::string_view s) {
    if (s.empty() || s.find(':') == std::string_view::npos) return false;
    for (char c : s) {
        if (!(std::isxdigit(static_cast<unsigned char>(c)) || c == ':' || c == '.')) return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Request helpers
// ---------------------------------------------------------------------------
std::string host_without_port(std::string_view h) {
    std::string s = lower(trim(h));
    if (s.empty()) return {};
    if (s.front() == '[') {                       // [v6]:port
        const auto close = s.find(']');
        if (close == std::string::npos) return {};
        const std::string rest = s.substr(close + 1);
        if (!rest.empty() && rest.front() != ':') return {};
        return s.substr(1, close - 1);
    }
    if (std::count(s.begin(), s.end(), ':') > 1) return s;   // bare v6, no port
    if (const auto colon = s.find(':'); colon != std::string::npos) s.resize(colon);
    while (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

bool is_ip_literal(std::string_view host) { return is_ipv4(host) || is_ipv6(host); }

bool is_loopback_ip(std::string_view ip) {
    const std::string s = lower(ip);
    if (s == "::1") return true;
    if (s.rfind("::ffff:", 0) == 0) return is_loopback_ip(std::string_view{s}.substr(7));
    return is_ipv4(s) && s.rfind("127.", 0) == 0;
}

bool is_loopback_host(std::string_view host) {
    const std::string h = host_without_port(host);
    return h == "localhost" || is_loopback_ip(h);
}

bool host_allowed(std::string_view host_header,
                  const std::vector<std::string>& machine_names,
                  const std::vector<std::string>& extra_hosts) {
    if (trim(host_header).empty()) return true;
    const std::string h = host_without_port(host_header);
    if (h.empty()) return false;
    if (h == "localhost" || is_ip_literal(h)) return true;
    for (const auto& n : machine_names) {
        const std::string m = lower(n);
        if (!m.empty() && (h == m || h == m + ".local")) return true;
    }
    for (const auto& n : extra_hosts) {
        if (!n.empty() && h == host_without_port(n)) return true;
    }
    return false;
}

std::string throttle_key(std::string_view peer_ip, std::string_view cf_connecting_ip) {
    const std::string cf = lower(trim(cf_connecting_ip));
    if (is_loopback_ip(peer_ip) && !cf.empty() && cf.size() <= 64) return "cf:" + cf;
    return lower(peer_ip);
}

std::vector<std::string> machine_names() {
    std::string name;
#if defined(_WIN32)
    // The NetBIOS name, which is also what Windows answers to on the LAN.
    // Read from the environment to keep <windows.h> out of this file.
    if (const char* v = std::getenv("COMPUTERNAME")) name = v;
#else
    char buf[256] = {0};
    if (::gethostname(buf, sizeof(buf) - 1) == 0) name = buf;
#endif
    std::vector<std::string> out;
    name = lower(trim(name));
    if (name.empty()) return out;
    out.push_back(name);
    if (const auto dot = name.find('.'); dot != std::string::npos && dot > 0)
        out.push_back(name.substr(0, dot));
    return out;
}

bool is_web_origin(std::string_view origin) {
    const std::string o = lower(trim(origin));
    return o.rfind("http://", 0) == 0 || o.rfind("https://", 0) == 0;
}

bool is_same_origin(std::string_view origin, std::string_view host_header) {
    if (!is_web_origin(origin)) return false;
    std::string o = lower(trim(origin));
    o = o.substr(o.find("://") + 3);
    while (!o.empty() && o.back() == '/') o.pop_back();
    const std::string h = lower(trim(host_header));
    if (h.empty()) return false;
    if (o == h) return true;
    // A default port may be spelled in one and not the other.
    const auto strip_default = [](std::string s) {
        for (const char* p : {":80", ":443"}) {
            const std::string suf{p};
            if (s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0) {
                s.resize(s.size() - suf.size());
                break;
            }
        }
        return s;
    };
    return strip_default(o) == strip_default(h);
}

bool is_tunnel_request(std::string_view cf_connecting_ip, std::string_view cf_ray,
                       std::string_view host_header, std::string_view tunnel_host) {
    if (!trim(cf_connecting_ip).empty() || !trim(cf_ray).empty()) return true;
    const std::string t = host_without_port(tunnel_host);
    return !t.empty() && host_without_port(host_header) == t;
}

std::optional<std::string> decode_url_path(std::string_view path) {
    const auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(path.size());
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] != '%') { out.push_back(path[i]); continue; }
        if (i + 2 >= path.size()) return std::nullopt;
        const int hi = hex(path[i + 1]), lo = hex(path[i + 2]);
        if (hi < 0 || lo < 0) return std::nullopt;
        const char c = static_cast<char>(hi * 16 + lo);
        if (c == '/' || c == '\\' || c == '%' || c == '\0') return std::nullopt;
        out.push_back(c);
        i += 2;
    }
    return out;
}

// ---------------------------------------------------------------------------
// RemoteAccess
// ---------------------------------------------------------------------------
void RemoteAccess::set_path(fs::path p) {
    std::lock_guard lock{mutex_};
    path_ = std::move(p);
}

bool RemoteAccess::load() {
    std::lock_guard lock{mutex_};
    if (path_.empty()) return true;            // in memory only: nothing to read
    std::error_code ec;
    if (!fs::exists(path_, ec)) return true;   // never configured: defaults
    try {
        std::ifstream in{path_, std::ios::binary};
        from_json_locked(json::parse(in));
        return true;
    } catch (const std::exception&) {
        // Keep the evidence, start closed.
        fs::rename(path_, fs::path{path_.string() + ".corrupt"}, ec);
        enabled_ = false;
        allowed_hosts_.clear();
        tunnel_host_.clear();
        return false;
    }
}

void RemoteAccess::from_json_locked(const json& j) {
    if (!j.is_object()) throw std::runtime_error("not an object");
    // A file from before carries "pin", "trustProxy" and "devices" as well.
    // They are not read: there is no PIN to pair with any more, and the
    // device tokens it minted are worth nothing.
    const auto on = j.find("enabled");
    enabled_ = on != j.end() && on->is_boolean() && on->get<bool>();
    allowed_hosts_.clear();
    if (const auto it = j.find("allowedHosts"); it != j.end() && it->is_array())
        for (const auto& h : *it) if (h.is_string()) allowed_hosts_.push_back(h.get<std::string>());
    const auto th = j.find("tunnelHost");
    tunnel_host_ = th != j.end() && th->is_string() ? host_without_port(th->get<std::string>())
                                                    : std::string{};
}

json RemoteAccess::to_json_locked() const {
    return json{{"version", 2}, {"enabled", enabled_}, {"allowedHosts", allowed_hosts_},
                {"tunnelHost", tunnel_host_}};
}

json RemoteAccess::to_json() const {
    std::lock_guard lock{mutex_};
    return to_json_locked();
}

bool RemoteAccess::save_locked() const {
    if (path_.empty()) return true;   // in-memory (tests)
    try {
        std::error_code ec;
        fs::create_directories(path_.parent_path(), ec);
        const fs::path tmp = path_.string() + ".tmp";
        {
            std::ofstream out{tmp, std::ios::binary | std::ios::trunc};
            if (!out) return false;
            out << to_json_locked().dump(2);
            out.flush();
            if (!out) return false;
        }
#if !defined(_WIN32)
        ::chmod(tmp.string().c_str(), S_IRUSR | S_IWUSR);
#endif
        fs::rename(tmp, path_, ec);
        if (ec) { fs::remove(tmp, ec); return false; }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool RemoteAccess::enabled() const {
    std::lock_guard lock{mutex_};
    return enabled_;
}

RemoteAccess::Result RemoteAccess::set_enabled(bool on) {
    std::lock_guard lock{mutex_};
    enabled_ = on;
    return save_locked() ? Result::Ok : Result::IoError;
}

std::vector<std::string> RemoteAccess::allowed_hosts() const {
    std::lock_guard lock{mutex_};
    return allowed_hosts_;
}

RemoteAccess::Result RemoteAccess::set_allowed_hosts(std::vector<std::string> hosts) {
    std::vector<std::string> clean;
    for (auto& h : hosts) {
        const std::string c = host_without_port(h);
        if (c.empty() || c.size() > 253) continue;
        if (std::find(clean.begin(), clean.end(), c) == clean.end()) clean.push_back(c);
        if (clean.size() >= 32) break;
    }
    std::lock_guard lock{mutex_};
    allowed_hosts_ = std::move(clean);
    return save_locked() ? Result::Ok : Result::IoError;
}

std::string RemoteAccess::tunnel_host() const {
    std::lock_guard lock{mutex_};
    return tunnel_host_;
}

RemoteAccess::Result RemoteAccess::set_tunnel_host(const std::string& host) {
    const std::string c = host_without_port(host);
    if (!trim(host).empty() && (c.empty() || c.size() > 253 || is_ip_literal(c)))
        return Result::BadValue;
    std::lock_guard lock{mutex_};
    tunnel_host_ = c;
    return save_locked() ? Result::Ok : Result::IoError;
}

std::vector<std::string> RemoteAccess::answer_hosts() const {
    std::lock_guard lock{mutex_};
    std::vector<std::string> out = allowed_hosts_;
    if (!tunnel_host_.empty()) out.push_back(tunnel_host_);
    return out;
}

} // namespace liveplay::core
