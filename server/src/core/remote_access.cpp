// remote_access.cpp — see the header for the model.
#include "liveplay/core/remote_access.hpp"

#include <sodium.h>

#include <algorithm>
#include <array>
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

void ensure_sodium() {
    // Idempotent and thread-safe after the first call; returns 1 when done.
    static const int once = sodium_init();
    (void)once;
}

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

std::string to_base64(const unsigned char* data, std::size_t len) {
    std::string out(sodium_base64_encoded_len(len, sodium_base64_VARIANT_URLSAFE_NO_PADDING), '\0');
    sodium_bin2base64(out.data(), out.size(), data, len, sodium_base64_VARIANT_URLSAFE_NO_PADDING);
    out.resize(std::char_traits<char>::length(out.c_str()));
    return out;
}

std::string hash_secret(std::string_view secret) {
    std::array<unsigned char, crypto_generichash_BYTES> h{};
    crypto_generichash(h.data(), h.size(),
                       reinterpret_cast<const unsigned char*>(secret.data()), secret.size(),
                       nullptr, 0);
    return to_base64(h.data(), h.size());
}

bool equal_ct(std::string_view a, std::string_view b) {
    // Lengths of a hash or a PIN are not secret (the PIN length is shown to
    // the phone so it can lay out its input); the contents are.
    if (a.size() != b.size()) return false;
    return sodium_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string random_hex(std::size_t bytes) {
    std::vector<unsigned char> buf(bytes);
    randombytes_buf(buf.data(), buf.size());
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (unsigned char c : buf) { out.push_back(kHex[c >> 4]); out.push_back(kHex[c & 15]); }
    return out;
}

// A device name is display text from a phone. Bounded and stripped of
// control characters; never empty.
std::string clean_device_name(std::string_view raw) {
    std::string out;
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7f) continue;
        out.push_back(static_cast<char>(c));
        if (out.size() >= 64) break;
    }
    out = trim(out);
    return out.empty() ? std::string{"Phone"} : out;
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
// PinThrottle
// ---------------------------------------------------------------------------
int PinThrottle::retry_after(const std::string& key, TimePoint now) const {
    using namespace std::chrono;
    TimePoint until = paused_until_;
    if (const auto it = entries_.find(key); it != entries_.end())
        until = std::max(until, it->second.blocked_until);
    if (now >= until) return 0;
    return static_cast<int>(duration_cast<seconds>(until - now).count()) + 1;
}

int PinThrottle::global_pause_remaining(TimePoint now) const {
    using namespace std::chrono;
    if (now >= paused_until_) return 0;
    return static_cast<int>(duration_cast<seconds>(paused_until_ - now).count()) + 1;
}

void PinThrottle::note_failure(const std::string& key, TimePoint now) {
    // Global budget: failures from any address inside the window.
    recent_.push_back(now);
    const auto horizon = now - limits_.global_window;
    recent_.erase(std::remove_if(recent_.begin(), recent_.end(),
                                 [&](TimePoint t) { return t < horizon; }),
                  recent_.end());
    if (static_cast<int>(recent_.size()) >= limits_.global_failures) {
        paused_until_ = now + limits_.global_pause;
        recent_.clear();
    }

    // Bound the table. Reaching the bound clears it rather than evicting an
    // entry an attacker chose; the global budget still holds meanwhile.
    if (entries_.size() >= limits_.max_tracked && !entries_.count(key)) entries_.clear();

    auto& e = entries_[key];
    if (++e.failures >= limits_.failures_before_block) {
        auto block = limits_.first_block;
        for (int i = 0; i < e.blocks && block < limits_.max_block; ++i) block *= 2;
        block = std::min(block, limits_.max_block);
        e.blocked_until = now + block;
        e.failures = 0;
        ++e.blocks;
    }
}

void PinThrottle::note_success(const std::string& key) { entries_.erase(key); }

void PinThrottle::clear() {
    entries_.clear();
    recent_.clear();
    paused_until_ = {};
}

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

std::string client_key(std::string_view peer_ip, std::string_view xff, bool trust_proxy) {
    if (trust_proxy && is_loopback_ip(peer_ip) && !trim(xff).empty()) {
        const std::string all{xff};
        const auto comma = all.rfind(',');
        const std::string last = trim(comma == std::string::npos ? std::string_view{all}
                                                                 : std::string_view{all}.substr(comma + 1));
        if (!last.empty()) return lower(last);
    }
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
bool RemoteAccess::valid_pin(const std::string& pin) {
    if (pin.size() < kPinMinLength || pin.size() > kPinMaxLength) return false;
    return std::all_of(pin.begin(), pin.end(),
                       [](unsigned char c) { return c >= '0' && c <= '9'; });
}

std::string RemoteAccess::make_pin(std::size_t length) {
    ensure_sodium();
    std::string out;
    for (std::size_t i = 0; i < length; ++i)
        out.push_back(static_cast<char>('0' + randombytes_uniform(10)));
    return out;
}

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
        pin_.clear();
        devices_.clear();
        allowed_hosts_.clear();
        trust_proxy_ = false;
        tunnel_host_.clear();
        return false;
    }
}

void RemoteAccess::from_json_locked(const json& j) {
    if (!j.is_object()) throw std::runtime_error("not an object");
    enabled_     = j.value("enabled", false);
    pin_         = j.value("pin", std::string{});
    if (!pin_.empty() && !valid_pin(pin_)) pin_.clear();
    if (enabled_ && pin_.empty()) enabled_ = false;   // never on without a PIN
    trust_proxy_ = j.value("trustProxy", false);
    allowed_hosts_.clear();
    if (const auto it = j.find("allowedHosts"); it != j.end() && it->is_array())
        for (const auto& h : *it) if (h.is_string()) allowed_hosts_.push_back(h.get<std::string>());
    tunnel_host_ = host_without_port(j.value("tunnelHost", std::string{}));
    devices_.clear();
    if (const auto it = j.find("devices"); it != j.end() && it->is_array()) {
        for (const auto& d : *it) {
            if (!d.is_object()) continue;
            Record r;
            r.device.id           = d.value("id", std::string{});
            r.device.name         = d.value("name", std::string{});
            r.device.created_at   = d.value("createdAt", std::int64_t{0});
            r.device.last_used_at = d.value("lastUsedAt", std::int64_t{0});
            r.device.away         = d.value("away", false);
            r.hash                = d.value("hash", std::string{});
            r.saved_use           = r.device.last_used_at;
            if (!r.device.id.empty() && !r.hash.empty()) devices_.push_back(std::move(r));
        }
    }
}

json RemoteAccess::to_json_locked() const {
    json devs = json::array();
    for (const auto& r : devices_) {
        devs.push_back({{"id", r.device.id}, {"name", r.device.name},
                        {"createdAt", r.device.created_at},
                        {"lastUsedAt", r.device.last_used_at}, {"away", r.device.away},
                        {"hash", r.hash}});
    }
    return json{{"version", 1}, {"enabled", enabled_}, {"pin", pin_},
                {"trustProxy", trust_proxy_}, {"allowedHosts", allowed_hosts_},
                {"tunnelHost", tunnel_host_}, {"devices", devs}};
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
    if (on && pin_.empty()) pin_ = make_pin();
    enabled_ = on;
    if (!on) { throttle_.clear(); redeem_throttle_.clear(); handovers_.clear(); }
    return save_locked() ? Result::Ok : Result::IoError;
}

std::string RemoteAccess::pin() const {
    std::lock_guard lock{mutex_};
    return pin_;
}

RemoteAccess::Result RemoteAccess::set_pin(const std::string& pin) {
    if (!valid_pin(pin)) return Result::BadPin;
    std::lock_guard lock{mutex_};
    pin_ = pin;
    throttle_.clear();   // a new secret: old guesses say nothing about it
    return save_locked() ? Result::Ok : Result::IoError;
}

RemoteAccess::Result RemoteAccess::rotate_pin() {
    std::lock_guard lock{mutex_};
    pin_ = make_pin(std::max(pin_.size(), kPinDefaultLength));
    throttle_.clear();
    return save_locked() ? Result::Ok : Result::IoError;
}

bool RemoteAccess::trust_proxy() const {
    std::lock_guard lock{mutex_};
    return trust_proxy_;
}

RemoteAccess::Result RemoteAccess::set_trust_proxy(bool on) {
    std::lock_guard lock{mutex_};
    trust_proxy_ = on;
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
        return Result::BadPin;   // "invalid value": a tunnel always has a name
    std::lock_guard lock{mutex_};
    if (c != tunnel_host_) handovers_.clear();   // they point at the old address
    tunnel_host_ = c;
    return save_locked() ? Result::Ok : Result::IoError;
}

std::vector<std::string> RemoteAccess::answer_hosts() const {
    std::lock_guard lock{mutex_};
    std::vector<std::string> out = allowed_hosts_;
    if (!tunnel_host_.empty()) out.push_back(tunnel_host_);
    return out;
}

std::optional<RemoteAccess::Handover> RemoteAccess::issue_handover(const std::string& name_hint,
                                                                   TimePoint now) {
    ensure_sodium();
    std::lock_guard lock{mutex_};
    if (!enabled_) return std::nullopt;
    handovers_.erase(std::remove_if(handovers_.begin(), handovers_.end(),
                                    [&](const PendingHandover& h) { return h.expires <= now; }),
                     handovers_.end());
    // Bounded: the oldest outstanding code goes first.
    if (handovers_.size() >= kMaxHandovers) handovers_.erase(handovers_.begin());

    std::array<unsigned char, 32> secret{};
    randombytes_buf(secret.data(), secret.size());
    const std::string code = std::string{kHandoverPrefix} + to_base64(secret.data(), secret.size());
    handovers_.push_back({hash_secret(code), now + std::chrono::seconds{kHandoverSeconds},
                          name_hint.empty() ? std::string{} : clean_device_name(name_hint)});
    return Handover{code, kHandoverSeconds};
}

RemoteAccess::PairResult RemoteAccess::redeem(const std::string& code, const std::string& device_name,
                                              const std::string& key, TimePoint now,
                                              std::int64_t now_unix) {
    ensure_sodium();
    std::lock_guard lock{mutex_};
    PairResult r;
    if (!enabled_) { r.status = PairStatus::Disabled; return r; }
    if (const int wait = redeem_throttle_.retry_after(key, now); wait > 0) {
        r.status = PairStatus::Locked;
        r.retry_after = wait;
        return r;
    }
    const std::string hash = hash_secret(code);
    auto it = std::find_if(handovers_.begin(), handovers_.end(), [&](const PendingHandover& h) {
        return h.expires > now && equal_ct(hash, h.hash);
    });
    if (code.rfind(kHandoverPrefix, 0) != 0 || it == handovers_.end()) {
        redeem_throttle_.note_failure(key, now);
        r.status = PairStatus::WrongPin;
        r.retry_after = redeem_throttle_.retry_after(key, now);
        return r;
    }
    const std::string hint = it->name_hint;
    handovers_.erase(it);                       // once, whatever happens next
    redeem_throttle_.note_success(key);
    const std::string name = !trim(device_name).empty() ? device_name
                           : !hint.empty()             ? hint
                                                       : std::string{"Phone"};
    return make_device_locked(name, now_unix, /*away=*/true);
}

RemoteAccess::PairResult RemoteAccess::make_device_locked(const std::string& name,
                                                          std::int64_t now_unix, bool away) {
    std::array<unsigned char, 32> secret{};
    randombytes_buf(secret.data(), secret.size());
    const std::string secret_b64 = to_base64(secret.data(), secret.size());

    Record rec;
    rec.device.id           = random_hex(8);
    rec.device.name         = clean_device_name(name);
    rec.device.created_at   = now_unix;
    rec.device.last_used_at = now_unix;
    rec.device.away         = away;
    rec.saved_use           = now_unix;
    rec.hash                = hash_secret(secret_b64);
    devices_.push_back(rec);
    // Bounded: the oldest unused pairing goes first.
    if (devices_.size() > 64) {
        auto oldest = std::min_element(devices_.begin(), devices_.end(),
            [](const Record& a, const Record& b) { return a.device.last_used_at < b.device.last_used_at; });
        devices_.erase(oldest);
    }
    save_locked();

    PairResult r;
    r.status = PairStatus::Ok;
    r.device = rec.device;
    r.token  = std::string{kDeviceTokenPrefix} + rec.device.id + "." + secret_b64;
    return r;
}

RemoteAccess::PairResult RemoteAccess::pair(const std::string& pin, const std::string& device_name,
                                            const std::string& key, TimePoint now,
                                            std::int64_t now_unix) {
    ensure_sodium();
    std::lock_guard lock{mutex_};
    PairResult r;
    if (!enabled_ || pin_.empty()) { r.status = PairStatus::Disabled; return r; }
    if (const int wait = throttle_.retry_after(key, now); wait > 0) {
        r.status = PairStatus::Locked;
        r.retry_after = wait;
        return r;
    }
    if (!equal_ct(pin, pin_)) {
        throttle_.note_failure(key, now);
        r.status = PairStatus::WrongPin;
        // If that failure started a block, say so now rather than on the next
        // try, so the phone can show the wait next to "wrong PIN".
        r.retry_after = throttle_.retry_after(key, now);
        return r;
    }
    throttle_.note_success(key);
    return make_device_locked(device_name, now_unix, /*away=*/false);
}

std::optional<RemoteAccess::Device> RemoteAccess::verify(std::string_view token,
                                                         std::int64_t now_unix) {
    ensure_sodium();
    if (token.rfind(kDeviceTokenPrefix, 0) != 0) return std::nullopt;
    token.remove_prefix(kDeviceTokenPrefix.size());
    const auto dot = token.find('.');
    if (dot == std::string_view::npos) return std::nullopt;
    const std::string id{token.substr(0, dot)};
    const std::string hash = hash_secret(token.substr(dot + 1));

    std::lock_guard lock{mutex_};
    if (!enabled_) return std::nullopt;
    for (auto it = devices_.begin(); it != devices_.end(); ++it) {
        if (it->device.id != id) continue;
        if (!equal_ct(hash, it->hash)) return std::nullopt;
        if (now_unix - it->device.last_used_at > kDeviceIdleSeconds) {
            devices_.erase(it);
            save_locked();
            return std::nullopt;
        }
        it->device.last_used_at = now_unix;
        if (now_unix - it->saved_use >= 3600) {
            it->saved_use = now_unix;
            save_locked();
        }
        return it->device;
    }
    return std::nullopt;
}

bool RemoteAccess::device_active(const std::string& id) const {
    std::lock_guard lock{mutex_};
    if (!enabled_) return false;
    return std::any_of(devices_.begin(), devices_.end(),
                       [&](const Record& r) { return r.device.id == id; });
}

std::vector<RemoteAccess::Device> RemoteAccess::devices() const {
    std::lock_guard lock{mutex_};
    std::vector<Device> out;
    for (const auto& r : devices_) out.push_back(r.device);
    return out;
}

bool RemoteAccess::revoke(const std::string& id) {
    std::lock_guard lock{mutex_};
    const auto before = devices_.size();
    devices_.erase(std::remove_if(devices_.begin(), devices_.end(),
                                  [&](const Record& r) { return r.device.id == id; }),
                   devices_.end());
    if (devices_.size() == before) return false;
    save_locked();
    return true;
}

std::size_t RemoteAccess::revoke_all() {
    std::lock_guard lock{mutex_};
    const auto n = devices_.size();
    devices_.clear();
    save_locked();
    return n;
}

int RemoteAccess::pause_remaining(TimePoint now) const {
    std::lock_guard lock{mutex_};
    return throttle_.global_pause_remaining(now);
}

} // namespace liveplay::core
