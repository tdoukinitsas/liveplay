// ============================================================================
// loopback_levels.cpp — what is each hardware channel actually playing?
// ----------------------------------------------------------------------------
// A helper for multichannel-e2e.js, not a test in itself. Records a playback
// device's own output by WASAPI loopback, so it needs Windows, and prints as
// JSON how loud each of the given tones is on every one of its channels.
//
// The server's meters cannot answer this. They sit ahead of the device, and
// issue #107 happened after them: the meters were right and the sound was not.
//
// usage: liveplay-loopback-levels <device name> <hz,hz,...>
// ============================================================================
#include <miniaudio.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr ma_uint32 kRate   = 48000;
constexpr ma_uint32 kFrames = kRate;      // one second: 1 Hz resolution
// A loopback stream can open with audio left over from before it started.
constexpr ma_uint32 kSkip   = kRate / 4;

struct Take {
    std::vector<float>     samples;       // interleaved, sized before starting
    ma_uint32              skipped = 0;
    ma_uint32              frames = 0;
    std::atomic<bool>      done{false};
};

void on_audio(ma_device* dev, void*, const void* in, ma_uint32 frames) {
    auto* take = static_cast<Take*>(dev->pUserData);
    if (!in || take->done.load()) return;
    if (take->skipped < kSkip) { take->skipped += frames; return; }
    const ma_uint32 n        = dev->capture.channels;
    const ma_uint32 take_now = frames < kFrames - take->frames ? frames : kFrames - take->frames;
    std::memcpy(take->samples.data() + static_cast<std::size_t>(take->frames) * n, in,
                static_cast<std::size_t>(take_now) * n * sizeof(float));
    take->frames += take_now;
    if (take->frames == kFrames) take->done.store(true);
}

// Peak level of one tone on one channel, dBFS. Hann-windowed, so a loud tone
// does not smear into its neighbours' readings.
double level_db(const Take& take, ma_uint32 channels, ma_uint32 channel, double hz) {
    constexpr double kTau = 6.283185307179586;
    double re = 0.0, im = 0.0;
    for (ma_uint32 s = 0; s < kFrames; ++s) {
        const double w = 0.5 - 0.5 * std::cos(kTau * s / kFrames);
        const double v = w * take.samples[static_cast<std::size_t>(s) * channels + channel];
        re += v * std::cos(kTau * hz * s / kRate);
        im += v * std::sin(kTau * hz * s / kRate);
    }
    const double peak = 4.0 * std::sqrt(re * re + im * im) / kFrames;   // window gain is 1/2
    return peak > 1.0e-10 ? 20.0 * std::log10(peak) : -200.0;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s <device name> <hz,hz,...>\n", argv[0]); return 2; }
    std::vector<double> tones;
    for (const char* p = argv[2]; *p;) {
        char* end = nullptr;
        tones.push_back(std::strtod(p, &end));
        if (end == p) { std::fprintf(stderr, "bad tone list\n"); return 2; }
        p = *end == ',' ? end + 1 : end;
    }

    ma_context ctx;
    const ma_backend wasapi[] = {ma_backend_wasapi};
    if (ma_context_init(wasapi, 1, nullptr, &ctx) != MA_SUCCESS) {
        std::fprintf(stderr, "loopback recording needs WASAPI\n");
        return 2;
    }
    ma_device_info* infos = nullptr;
    ma_uint32 count = 0;
    ma_context_get_devices(&ctx, &infos, &count, nullptr, nullptr);
    ma_device_info* found = nullptr;
    for (ma_uint32 i = 0; i < count; ++i) if (std::string{infos[i].name} == argv[1]) found = &infos[i];
    if (!found) { std::fprintf(stderr, "no playback device '%s'\n", argv[1]); return 2; }

    Take take;
    ma_device_config cfg   = ma_device_config_init(ma_device_type_loopback);
    cfg.capture.pDeviceID  = &found->id;
    cfg.capture.format     = ma_format_f32;
    cfg.capture.channels   = 0;            // every channel, unconverted
    cfg.sampleRate         = kRate;
    cfg.dataCallback       = on_audio;
    cfg.pUserData          = &take;
    ma_device dev;
    if (ma_device_init(&ctx, &cfg, &dev) != MA_SUCCESS) {
        std::fprintf(stderr, "could not record '%s'\n", argv[1]);
        return 2;
    }
    const ma_uint32 channels = dev.capture.channels;
    take.samples.assign(static_cast<std::size_t>(kFrames) * channels, 0.0f);
    ma_device_start(&dev);
    for (int i = 0; i < 100 && !take.done.load(); ++i) 
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    ma_device_uninit(&dev);
    ma_context_uninit(&ctx);
    if (!take.done.load()) { std::fprintf(stderr, "nothing was played for 5 s\n"); return 3; }

    std::printf("{\"channels\":%u,\"levels\":[", channels);
    for (ma_uint32 c = 0; c < channels; ++c) {
        std::printf("%s[", c ? "," : "");
        for (std::size_t t = 0; t < tones.size(); ++t)
            std::printf("%s%.1f", t ? "," : "", level_db(take, channels, c, tones[t]));
        std::printf("]");
    }
    std::printf("]}\n");
    return 0;
}
