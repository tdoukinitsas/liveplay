// ============================================================================
// device_channels_test.cpp — lane N comes out of hardware channel N, only.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Issue #107: a sound sent to channel 1 of a 16-channel interface was also
// heard on 3, 5 and 7, and channels 3 and up could not be reached. This opens
// playback devices through init_playback_device() on a fake miniaudio backend,
// so any width and channel layout can be tried with no sound card, and reads
// what the "hardware" is handed. The conversion under test is miniaudio's own.
// ============================================================================
#include "liveplay/audio/device_open.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using liveplay::audio::init_playback_device;

static int failures = 0;
static void check(const std::string& what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(),
                detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

// ---- The fake hardware ----------------------------------------------------
// The layout the next device to be opened has.
static std::vector<ma_channel> g_hw;

static void describe(ma_device_descriptor* d) {
    d->format             = ma_format_f32;
    d->channels           = static_cast<ma_uint32>(g_hw.size());
    d->sampleRate         = 48000;
    d->periodSizeInFrames = 256;
    d->periodCount        = 3;
    ma_channel_map_init_blank(d->channelMap, MA_MAX_CHANNELS);
    std::copy(g_hw.begin(), g_hw.end(), d->channelMap);
}
static ma_result fake_context_init(ma_context*, const ma_context_config*, ma_backend_callbacks* cb) {
    cb->onContextUninit           = [](ma_context*) { return MA_SUCCESS; };
    cb->onContextEnumerateDevices = [](ma_context*, ma_enum_devices_callback_proc, void*) { return MA_SUCCESS; };
    cb->onContextGetDeviceInfo    = [](ma_context*, ma_device_type, const ma_device_id*, ma_device_info*) { return MA_SUCCESS; };
    cb->onDeviceInit              = [](ma_device*, const ma_device_config*, ma_device_descriptor* playback,
                                       ma_device_descriptor*) { describe(playback); return MA_SUCCESS; };
    cb->onDeviceUninit            = [](ma_device*) { return MA_SUCCESS; };
    cb->onDeviceStart             = [](ma_device*) { return MA_SUCCESS; };
    cb->onDeviceStop              = [](ma_device*) { return MA_SUCCESS; };
    return MA_SUCCESS;
}

static std::vector<ma_channel> standard(ma_uint32 channels) {
    std::vector<ma_channel> map(channels);
    ma_channel_map_init_standard(ma_standard_channel_map_default, map.data(), channels, channels);
    return map;
}

// ---- One lane in, every hardware channel out ------------------------------
static ma_uint32 g_lane = 0;
static void feed_one_lane(ma_device* dev, void* out, const void*, ma_uint32 frames) {
    const ma_uint32 n = dev->playback.channels;
    auto* f = static_cast<float*>(out);
    std::fill_n(f, frames * n, 0.0f);
    for (ma_uint32 s = 0; s < frames; ++s) if (g_lane < n) f[s * n + g_lane] = 1.0f;
}
static std::vector<float> play_lane(ma_device* dev, ma_uint32 lane) {
    g_lane = lane;
    const ma_uint32 n = dev->playback.internalChannels;
    std::vector<float> hw(256 * n, 0.0f);
    ma_device_handle_backend_data_callback(dev, hw.data(), nullptr, 256);
    return {hw.end() - n, hw.end()};      // the last frame
}
static bool near_to(float a, float b) { return std::fabs(a - b) < 1.0e-4f; }

// True when lane k lands on channel k at unity and on no other, for every
// channel. Lanes past the hardware's width must land nowhere.
static bool straight_through(ma_device* dev, std::string& detail) {
    const ma_uint32 hw = dev->playback.internalChannels;
    for (ma_uint32 lane = 0; lane < std::max(hw, dev->playback.channels); ++lane) {
        const auto out = play_lane(dev, lane);
        for (ma_uint32 c = 0; c < hw; ++c) {
            const float want = (c == lane && lane < dev->playback.channels) ? 1.0f : 0.0f;
            if (!near_to(out[c], want)) {
                detail = "lane " + std::to_string(lane + 1) + " reads " + std::to_string(out[c]) +
                         " on channel " + std::to_string(c + 1);
                return false;
            }
        }
    }
    return true;
}

int main() {
    ma_context_config cc = ma_context_config_init();
    cc.custom.onContextInit = fake_context_init;
    const ma_backend backends[] = {ma_backend_custom};
    ma_context ctx;
    if (ma_context_init(backends, 1, &cc, &ctx) != MA_SUCCESS) {
        std::printf("FAIL  the fake backend did not start\n");
        return 1;
    }

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format  = ma_format_f32;
    cfg.sampleRate       = 48000;
    cfg.dataCallback     = feed_one_lane;
    // Otherwise miniaudio holds part of a period back between calls, and a
    // reading starts with the previous lane's audio.
    cfg.noFixedSizedCallback = MA_TRUE;

    // The harness has to be able to see the fault, or its silence means
    // nothing: the old way of opening a 16-channel device, bleed and all.
    {
        g_hw = standard(16);
        ma_device_config old = cfg;
        old.playback.channels = 2;
        ma_device dev;
        if (ma_device_init(&ctx, &old, &dev) == MA_SUCCESS) {
            const auto out = play_lane(&dev, 0);
            check("a 2-channel open does bleed onto 3, 5 and 7 (the harness can hear it)",
                  near_to(out[0], 1.0f) && out[2] > 0.1f && out[4] > 0.1f && out[6] > 0.1f);
            ma_device_uninit(&dev);
        } else check("a 2-channel open does bleed (the harness can hear it)", false, "init failed");
    }

    struct Layout { std::string name; std::vector<ma_channel> map; };
    std::vector<Layout> layouts;
    for (const ma_uint32 n : {2u, 4u, 6u, 8u, 10u, 16u, 32u, 64u})
        layouts.push_back({std::to_string(n) + " channels", standard(n)});
    layouts.push_back({"4 channels laid out as quad",
                       {MA_CHANNEL_FRONT_LEFT, MA_CHANNEL_FRONT_RIGHT,
                        MA_CHANNEL_BACK_LEFT, MA_CHANNEL_BACK_RIGHT}});
    // What macOS reports for an interface whose channels are not speakers.
    layouts.push_back({"8 unlabelled channels", std::vector<ma_channel>(8, MA_CHANNEL_NONE)});
    {
        std::vector<ma_channel> aux;
        for (int i = 0; i < 16; ++i) aux.push_back(static_cast<ma_channel>(MA_CHANNEL_AUX_0 + i));
        layouts.push_back({"16 discrete channels", aux});
    }

    for (const auto& l : layouts) {
        g_hw = l.map;
        ma_device dev;
        // A stale request for two channels must make no difference.
        ma_device_config asked = cfg;
        asked.playback.channels = 2;
        if (init_playback_device(&ctx, asked, &dev) != MA_SUCCESS) {
            check(l.name + ": opens", false);
            continue;
        }
        std::string detail;
        const bool ok = dev.playback.channels == l.map.size() && straight_through(&dev, detail);
        check(l.name + ": every lane on its own channel and no other", ok, detail);
        ma_device_uninit(&dev);
    }

    // ---- One channel: both sides are heard --------------------------------
    for (const auto label : {MA_CHANNEL_MONO, MA_CHANNEL_FRONT_CENTER}) {
        g_hw = {static_cast<ma_channel>(label)};
        ma_device dev;
        const std::string name = label == MA_CHANNEL_MONO ? "mono" : "centre-labelled mono";
        if (init_playback_device(&ctx, cfg, &dev) != MA_SUCCESS) { check(name + ": opens", false); continue; }
        const float l = play_lane(&dev, 0)[0], r = play_lane(&dev, 1)[0];
        check(name + ": left and right fold in equally",
              dev.playback.channels == 2 && near_to(l, 0.5f) && near_to(r, 0.5f),
              std::to_string(l) + " / " + std::to_string(r));
        ma_device_uninit(&dev);
    }

    // ---- The default device is swapped while it is open --------------------
    // Backends report the new hardware through ma_device_post_init(); the lane
    // count stays what it was.
    const auto swap_to = [&](ma_device& dev, ma_uint32 channels) {
        g_hw = standard(channels);
        ma_device_descriptor d{};
        describe(&d);
        return ma_device_post_init(&dev, ma_device_type_playback, &d, nullptr) == MA_SUCCESS;
    };
    for (const auto& [from, to] : {std::pair{2u, 16u}, std::pair{2u, 8u}, std::pair{1u, 16u},
                                   std::pair{16u, 2u}, std::pair{8u, 2u}}) {
        g_hw = standard(from);
        ma_device dev;
        const std::string name = "default device moves from " + std::to_string(from) + " to " +
                                 std::to_string(to) + " channels";
        if (init_playback_device(&ctx, cfg, &dev) != MA_SUCCESS || !swap_to(dev, to)) {
            check(name, false, "init failed");
            continue;
        }
        std::string detail;
        check(name + ": still no bleed", straight_through(&dev, detail), detail);
        ma_device_uninit(&dev);
    }

    ma_context_uninit(&ctx);
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
