// =============================================================================
// events/plugin_osc.cpp — Open Sound Control over UDP
// -----------------------------------------------------------------------------
// The lingua franca of lighting desks (Eos, grandMA, QLab, Companion...). A
// connection is a host + port; the one action sends a single OSC 1.0 message.
// Messages are built with the shared OSC codec (liveplay/events/osc.hpp);
// asio, which comes with Crow, carries them.
//
// A Remote pane fader can drive any OSC address too ("levels": "level"), as a
// float in the device's own terms: an X32-style fader position, dB, or linear
// gain. OSC is send-only here, so the pane shows what LivePlay last sent.
// =============================================================================
#include "liveplay/events/osc.hpp"
#include "liveplay/events/plugin.hpp"

#include <asio.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <optional>

namespace liveplay::events {
namespace {

// One OSC message from the event's args: [{ type: i|f|s|T|F|N, value }].
std::optional<osc::Message> build_message(const std::string& address, const json& args,
                                          std::string& error) {
    osc::Message m{address, {}};
    if (args.is_array()) {
        for (const auto& a : args) {
            if (!a.is_object()) continue;
            const std::string type = opt_string(a, "type", "s");
            if (type == "i")      m.args.push_back(osc::Arg::integer(opt_int(a, "value", 0)));
            else if (type == "f") m.args.push_back(osc::Arg::real(static_cast<float>(opt_number(a, "value", 0.0))));
            else if (type == "s") m.args.push_back(osc::Arg::string(opt_string(a, "value")));
            else if (type == "T" || type == "F" || type == "N") {
                osc::Arg tag;
                tag.type = type[0];
                m.args.push_back(tag);
            } else {
                error = "unsupported OSC argument type '" + type + "'";
                return std::nullopt;
            }
        }
    }
    return m;
}

// The X32 / X Air fader law (0.0 = -inf, 0.75 = 0 dB, 1.0 = +10 dB): what most
// desks that take a fader position over OSC expect.
double db_to_fader(double db) {
    if (db <= -90.0) return 0.0;
    double f;
    if (db < -60.0)      f = (db + 90.0) / 480.0;
    else if (db < -30.0) f = (db + 70.0) / 160.0;
    else if (db < -10.0) f = (db + 50.0) / 80.0;
    else                 f = (db + 30.0) / 40.0;
    return std::clamp(f, 0.0, 1.0);
}

class OscPlugin final : public Plugin {
public:
    std::string id() const override { return "osc"; }

    json schema() const override {
        const json arg_types = options_list({
            {"i", "Integer"}, {"f", "Float"}, {"s", "String"},
            {"T", "True"}, {"F", "False"}, {"N", "Nil"},
        });
        return json{
            {"id", "osc"},
            {"label", "OSC"},
            {"icon", "settings_input_antenna"},
            {"description", "Open Sound Control over UDP: lighting desks, QLab, Companion and more."},
            {"needsConnection", true},
            {"connectionFields", json::array({
                field("host", "Host", "string",
                      {{"default", "127.0.0.1"}, {"required", true},
                       {"placeholder", "192.168.1.50"}}),
                field("port", "Port", "integer",
                      {{"default", 8000}, {"min", 1}, {"max", 65535}, {"required", true}}),
            })},
            // The Remote pane's live faders (Plugin::set_level).
            {"levels", json::array({
                json{{"id", "level"}, {"label", "Level"}, {"summary", "{address}"},
                     {"min", -90.0}, {"max", 10.0}, {"unit", "dB"},
                     // A mute button only when there is somewhere to send it.
                     {"mute", "muteAddress"}, {"feedback", false},
                     {"fields", json::array({
                         field("address", "Address", "string",
                               {{"default", "/ch/01/mix/fader"}, {"required", true},
                                {"placeholder", "/ch/01/mix/fader"}}),
                         field("scale", "Sends", "enum",
                               {{"default", "fader"},
                                {"options", options_list({{"fader", "Fader position 0–1 (X32, X Air)"},
                                                          {"db", "dB"},
                                                          {"gain", "Linear gain (1 = 0 dB)"}})}}),
                         field("muteAddress", "Mute address", "string",
                               {{"default", ""}, {"placeholder", "/ch/01/mix/on"},
                                {"help", "Optional. Leave empty for a fader without a mute button."}}),
                         field("muteValue", "Muted is", "enum",
                               {{"default", "0"},
                                {"options", options_list({{"0", "0 (an ON switch, as on an X32)"},
                                                          {"1", "1 (a mute switch)"}})}}),
                     })}},
            })},
            {"actions", json::array({
                json{
                    {"id", "message"},
                    {"label", "Send message"},
                    {"summary", "{address}"},
                    {"fields", json::array({
                        field("address", "Address", "string",
                              {{"default", "/cue/1/go"}, {"required", true},
                               {"placeholder", "/eos/cue/1/go"}}),
                        field("args", "Arguments", "list",
                              {{"default", json::array()},
                               {"fields", json::array({
                                   field("type", "Type", "enum",
                                         {{"options", arg_types}, {"default", "i"}}),
                                   field("value", "Value", "string",
                                         {{"default", ""},
                                          {"showIf", {{"field", "type"},
                                                      {"equals", json::array({"i", "f", "s"})}}}}),
                               })}}),
                    })},
                },
            })},
        };
    }

    Result execute(const Job& job) override {
        const std::string host = opt_string(job.connection, "host");
        const int port = opt_int(job.connection, "port", 0);
        if (host.empty() || port <= 0 || port > 65535)
            return Result::fail("OSC connection needs a host and a port");
        if (job.action != "message") return Result::fail("unknown OSC action '" + job.action + "'");

        const std::string address = opt_string(job.options, "address");
        if (address.empty() || address[0] != '/')
            return Result::fail("OSC address must start with '/'");

        std::string error;
        const auto message = build_message(
            address, job.options.contains("args") ? job.options["args"] : json::array(), error);
        if (!message) return Result::fail(error);
        return send(host, port, *message);
    }

    Result set_level(const json& connection, const LevelTarget& target,
                     std::optional<double> db, std::optional<bool> muted) override {
        const std::string host = opt_string(connection, "host");
        const int port = opt_int(connection, "port", 0);
        if (host.empty() || port <= 0 || port > 65535)
            return Result::fail("OSC connection needs a host and a port");
        if (target.kind != "level") return Result::fail("unknown OSC level '" + target.kind + "'");
        if (db) {
            const std::string address = opt_string(target.options, "address");
            if (address.empty() || address[0] != '/') return Result::fail("OSC address must start with '/'");
            if (!std::isfinite(*db)) return Result::fail("the level isn't a number");
            const double v = std::clamp(*db, -90.0, 10.0);
            const std::string scale = opt_string(target.options, "scale", "fader");
            double out;
            if (scale == "db")        out = v;
            else if (scale == "gain") out = v <= -90.0 ? 0.0 : std::pow(10.0, v / 20.0);
            else                      out = db_to_fader(v);
            if (auto r = send(host, port, {address, {osc::Arg::real(static_cast<float>(out))}}); !r.ok)
                return r;
        }
        if (muted) {
            const std::string address = opt_string(target.options, "muteAddress");
            if (address.empty()) return Result::fail("this level has no mute address");
            if (address[0] != '/') return Result::fail("OSC address must start with '/'");
            const bool on_switch = opt_string(target.options, "muteValue", "0") != "1";
            const int value = *muted ? (on_switch ? 0 : 1) : (on_switch ? 1 : 0);
            if (auto r = send(host, port, {address, {osc::Arg::integer(value)}}); !r.ok) return r;
        }
        return {};
    }

private:
    Result send(const std::string& host, int port, const osc::Message& message) {
        const std::string packet = osc::encode(message);

        // Resolved outside the socket's lock, and remembered for a while: a
        // name that doesn't resolve (a desk that isn't on the network yet)
        // waits out the DNS timeout, and doing that under the lock held every
        // other OSC connection, and its Tests, behind it.
        asio::error_code ec;
        const auto target = resolve(host, port, ec);
        if (!target) return Result::fail("can't resolve '" + host + "': " + ec.message());

        // One socket for the plugin, guarded: execute() is called from the
        // connections' lanes and from Test requests at the same time.
        std::lock_guard lock{mutex_};
        if (!socket_.is_open()) {
            socket_.open(asio::ip::udp::v4(), ec);
            if (ec) return Result::fail("can't open UDP socket: " + ec.message());
            // Lets a desk listen on a broadcast address too.
            socket_.set_option(asio::socket_base::broadcast(true), ec);
        }
        socket_.send_to(asio::buffer(packet), *target, 0, ec);
        if (ec) {
            socket_.close();
            return Result::fail("send failed: " + ec.message());
        }
        return {};
    }

    // host:port → where it resolved, for kResolveFor. A failure isn't kept, so
    // a desk that comes online is found on the next event.
    std::optional<asio::ip::udp::endpoint> resolve(const std::string& host, int port,
                                                   asio::error_code& ec) {
        constexpr auto kResolveFor = std::chrono::seconds{30};
        const std::string key = host + ":" + std::to_string(port);
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock{resolved_mutex_};
            if (auto it = resolved_.find(key); it != resolved_.end() && now - it->second.at < kResolveFor)
                return it->second.endpoint;
        }
        asio::io_context ctx;
        asio::ip::udp::resolver resolver{ctx};
        auto endpoints = resolver.resolve(asio::ip::udp::v4(), host, std::to_string(port), ec);
        if (ec || endpoints.empty()) {
            if (!ec) ec = asio::error::host_not_found;
            return std::nullopt;
        }
        const auto endpoint = endpoints.begin()->endpoint();
        std::lock_guard lock{resolved_mutex_};
        resolved_[key] = Resolved{endpoint, now};
        return endpoint;
    }

    struct Resolved {
        asio::ip::udp::endpoint               endpoint;
        std::chrono::steady_clock::time_point at;
    };
    std::mutex                      resolved_mutex_;
    std::map<std::string, Resolved> resolved_;

    std::mutex             mutex_;
    asio::io_context       io_;
    asio::ip::udp::socket  socket_{io_};
};

} // namespace

std::unique_ptr<Plugin> make_osc_plugin(Host&) { return std::make_unique<OscPlugin>(); }

} // namespace liveplay::events
