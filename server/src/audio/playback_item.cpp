// ============================================================================
// playback_item.cpp — see playback_item.hpp.
// ============================================================================
#include "liveplay/audio/playback_item.hpp"
#include "liveplay/logger.hpp"
#include "liveplay/util/unicode_path.hpp"

#include <miniaudio.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace liveplay::audio {

namespace {

constexpr float kHalfPi = 1.57079632679f;

inline float db_to_lin(float db) noexcept {
    if (db <= -120.0f) return 0.0f;
    return std::pow(10.0f, db * 0.05f);
}

// A sample no recording contains: not a number, infinite, or absurdly large
// (a damaged 32-bit float file). One of them would stay in the filters it
// passed through for good, and silence that bus until it was rebuilt.
inline Sample usable(Sample v) noexcept {
    constexpr Sample kMost = 1.0e6f;   // +120 dB
    return v > -kMost && v < kMost ? v : 0.0f;   // false for NaN as well
}

// Deinterleave `src` (frame_count × ch frames) into per-channel buffers `dst`.
// Out-of-range source channels copy from the closest in-range channel; LTC
// virtual channel is handled separately by the caller.
inline void deinterleave_to(const Sample* src,
                            std::size_t   frame_count,
                            ChannelCount  file_ch,
                            Sample* const* dst,
                            ChannelCount  dst_ch) noexcept {
    for (ChannelCount c = 0; c < dst_ch; ++c) {
        Sample* d = dst[c];
        if (c < file_ch) {
            for (std::size_t i = 0; i < frame_count; ++i) {
                d[i] = usable(src[i * file_ch + c]);
            }
        } else {
            // The caller may pass extra dst channels (e.g. LTC slot). Silence.
            std::memset(d, 0, frame_count * sizeof(Sample));
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------

PlaybackItem::PlaybackItem(PlaybackItemDesc desc)
    : desc_(std::move(desc)) {
    gain_target_linear_.store(1.0f);
    gain_current_linear_.store(1.0f);
    fade_in_ms_.store(desc_.fade_in_duration.count());
    fade_out_ms_.store(desc_.fade_out_duration.count());
    stop_fade_ms_.store(desc_.fade_out_duration.count());
    ltc_enabled_atomic_.store(desc_.ltc_enabled);
    ltc_offset_ns_.store(desc_.ltc_offset.count());
    if (desc_.ltc_enabled) {
        ltc_ = std::make_unique<LTCGenerator>();
        ltc_->configure(desc_.mix_sample_rate, desc_.ltc_frame_rate, desc_.ltc_offset);
    }
}

PlaybackItem::~PlaybackItem() {
    unload();
}

bool PlaybackItem::load() {
    // Never swap the decoder out from under active playback — reset transport,
    // playhead and fade state first (mirrors unload()'s stop_now()).
    start_frames_.store(0, std::memory_order_relaxed);
    stop_now();
    std::lock_guard lock{decoder_mutex_};

    decoder_ready_ = false;
    decode_error_.store(false, std::memory_order_relaxed);
    if (decoder_) {
        ma_decoder_uninit(decoder_.get());
        decoder_.reset();
    }

    decoder_ = std::make_unique<ma_decoder>();
    ma_decoder_config cfg = ma_decoder_config_init(
        ma_format_f32,
        /*channels (0 = native)*/ 0,
        desc_.mix_sample_rate);

    // UTF-8 path for logs and JSON; native open uses the platform's preferred
    // encoding (UTF-16 on Windows so non-ASCII filenames work).
    const std::string path_utf8 = util::path_to_utf8(desc_.file_path);

    // Diagnose path-encoding issues up front: if the path doesn't make it to
    // the filesystem layer intact, miniaudio's "Resource does not exist"
    // becomes ambiguous. fs::exists uses native wide-char syscalls on Windows.
    std::error_code ec;
    const bool path_exists = std::filesystem::exists(desc_.file_path, ec);
    if (!path_exists) {
        Logger::error("PlaybackItem[{}] file not found at '{}' (fs::exists=false, ec={})",
                      desc_.id.value, path_utf8, ec.message());
        decoder_.reset();
        return false;
    }

#if defined(_WIN32)
    const std::wstring path_w = desc_.file_path.wstring();
    const ma_result rv = ma_decoder_init_file_w(path_w.c_str(), &cfg, decoder_.get());
#else
    const std::string path_str = desc_.file_path.string();
    const ma_result rv = ma_decoder_init_file(path_str.c_str(), &cfg, decoder_.get());
#endif
    if (rv != MA_SUCCESS) {
        Logger::error("PlaybackItem[{}] decoder init failed for '{}': {}",
                      desc_.id.value, path_utf8, ma_result_description(rv));
        decoder_.reset();
        return false;
    }

    ma_uint32 ch = 0;
    ma_decoder_get_data_format(decoder_.get(), nullptr, &ch, nullptr, nullptr, 0);
    if (ch == 0) ch = desc_.fallback_channels;
    file_channels_ = static_cast<ChannelCount>(ch);

    const ChannelCount total = file_channels_ + (desc_.ltc_enabled ? 1u : 0u);
    resize_meters(total);

    // Pre-size the interleaved decode staging buffer so render_block() doesn't
    // allocate on the audio thread for the common fixed-block-size case.
    interleave_buf_.assign(
        static_cast<std::size_t>(desc_.render_block) *
            std::max<ChannelCount>(1u, file_channels_), 0.0f);

    decoder_ready_ = true;
    Logger::info("PlaybackItem[{}] loaded '{}' ({} ch, {} Hz mix-rate, LTC={})",
                 desc_.id.value, path_utf8, file_channels_,
                 desc_.mix_sample_rate, desc_.ltc_enabled ? "on" : "off");
    return true;
}

void PlaybackItem::unload() {
    join_head_job();
    stop_now();
    std::lock_guard lock{decoder_mutex_};
    if (decoder_) {
        ma_decoder_uninit(decoder_.get());
        decoder_.reset();
    }
    decoder_ready_ = false;
}

ChannelCount PlaybackItem::source_channel_count() const noexcept {
    return file_channels_ + (ltc_enabled_atomic_.load(std::memory_order_relaxed) ? 1u : 0u);
}

PlaybackItemStats PlaybackItem::stats() const noexcept {
    PlaybackItemStats s;
    // Acquire: the sequencer reads the transport and then take_fade_out_completed();
    // the audio thread stores the flag before the transport, so on a weakly
    // ordered CPU a relaxed load could see Stopped without the flag (N-S6).
    s.transport       = transport_.load(std::memory_order_acquire);
    s.playhead_frame  = playhead_frames_.load(std::memory_order_relaxed);
    s.playhead_seconds =
        static_cast<double>(s.playhead_frame) / static_cast<double>(desc_.mix_sample_rate);
    s.source_channels = source_channel_count();
    s.file_loaded     = decoder_ready_;
    return s;
}

MeterSnapshot PlaybackItem::source_meter(ChannelIndex ch) const noexcept {
    if (ch >= source_meters_.size() || !source_meters_[ch]) return {};
    return source_meters_[ch]->snapshot();
}

MeterSnapshot PlaybackItem::source_meter_consume(ChannelIndex ch) noexcept {
    if (ch >= source_meters_.size() || !source_meters_[ch]) return {};
    return source_meters_[ch]->snapshot_consume_max();
}

void PlaybackItem::play() {
    if (!decoder_ready_) {
        Logger::warn("PlaybackItem[{}] play() ignored — decoder not ready", desc_.id.value);
        return;
    }
    const TransportState st = transport_.load(std::memory_order_acquire);
    if (st == TransportState::Playing || st == TransportState::FadingIn) return;
    // A paused cue resumes in place — don't restart the fade envelope (which
    // would snap the gain and re-run the fade-in).
    if (st == TransportState::Paused) { resume(); return; }

    stop_requested_.store(false, std::memory_order_release);

    // From Stopped, rewind to the start frame if a fade-out or natural end
    // left the decoder elsewhere. The audio thread does not touch a Stopped
    // item, so the playhead can be written here without racing it.
    if (st == TransportState::Stopped) {
        const auto start = start_frames_.load(std::memory_order_relaxed);
        if (playhead_frames_.load(std::memory_order_relaxed) != start) {
            std::lock_guard lock{decoder_mutex_};
            if (decoder_) ma_decoder_seek_to_pcm_frame(decoder_.get(), start);
            playhead_frames_.store(start, std::memory_order_release);
            if (ltc_) ltc_->reset(std::chrono::nanoseconds{ltc_offset_ns_.load()});
        }
    }

    // A new play: the level ramp of the last one (if a stop and this play
    // landed between two audio blocks) is dropped by the audio thread.
    play_gain_seq_.store(gain_seq_.load(std::memory_order_acquire), std::memory_order_release);
    play_seq_.fetch_add(1, std::memory_order_acq_rel);

    // Reset natural-end flags so take_natural_end() doesn't fire for a
    // stale previous play on this same item.
    stopped_naturally_.store(false, std::memory_order_release);
    fading_out_naturally_.store(false, std::memory_order_release);
    fade_out_completed_.store(false, std::memory_order_release);

    // Fade in from the CURRENT gain, not a hardcoded 0. Re-triggering a cue that
    // is mid stop-fade (FadingOut) would otherwise dip to silence before fading
    // back up — an audible click/dip. From Stopped the current gain is whatever
    // stop_now() left (the target), so start from 0 to actually fade in.
    const float from = (st == TransportState::FadingOut)
                           ? gain_current_linear_.load(std::memory_order_acquire)
                           : 0.0f;

    // Begin a fade-in if configured; otherwise jump straight to full gain.
    const auto fade = desc_.fade_in_duration;
    if (fade.count() > 0) {
        start_fade(/*from*/ from,
                   /*to*/   gain_target_linear_.load(),
                   fade,
                   TransportState::FadingIn,
                   TransportState::Playing);
    } else {
        gain_current_linear_.store(gain_target_linear_.load(), std::memory_order_release);
        transport_.store(TransportState::Playing, std::memory_order_release);
    }
}

void PlaybackItem::stop() {
    stop(std::chrono::milliseconds{stop_fade_ms_.load(std::memory_order_acquire)});
}

void PlaybackItem::stop(std::chrono::milliseconds fade) {
    const TransportState st = transport_.load(std::memory_order_acquire);
    if (st == TransportState::Stopped) return;
    // Before the transport changes, so whoever sees the change sees this too.
    stop_requested_.store(true, std::memory_order_release);
    // A paused cue is already silent: a fade from there would play it again
    // for the length of the fade.
    if (st == TransportState::Paused) { stop_now(); return; }
    if (st == TransportState::FadingOut) {
        // Honour an explicit stop even when the item is already fading naturally
        // (e.g. reached its out-point). Cutting it immediately prevents audible
        // overlap with the next item that is about to start.
        stop_now();
        return;
    }

    // User-initiated stop: cancel natural-end tracking so the sequencer
    // doesn't auto-advance after this explicit stop.
    fading_out_naturally_.store(false, std::memory_order_release);

    if (fade.count() > 0) {
        start_fade(/*from*/ gain_current_linear_.load(),
                   /*to*/   0.0f,
                   fade,
                   TransportState::FadingOut,
                   TransportState::Stopped);
    } else {
        stop_now();
    }
}

void PlaybackItem::stop_now() {
    stopped_naturally_.store(false, std::memory_order_release);
    fading_out_naturally_.store(false, std::memory_order_release);
    fade_out_completed_.store(false, std::memory_order_release);
    transport_.store(TransportState::Stopped, std::memory_order_release);
    gain_current_linear_.store(gain_target_linear_.load(), std::memory_order_release);
    fade_duration_samples_.store(0, std::memory_order_relaxed);
    fade_elapsed_samples_.store(0, std::memory_order_relaxed);
    const auto start = start_frames_.load(std::memory_order_relaxed);
    playhead_frames_.store(start, std::memory_order_relaxed);

    std::lock_guard lock{decoder_mutex_};
    if (decoder_) ma_decoder_seek_to_pcm_frame(decoder_.get(), start);
    if (ltc_) ltc_->reset(std::chrono::nanoseconds{ltc_offset_ns_.load()});
}

void PlaybackItem::pause() {
    const TransportState st = transport_.load(std::memory_order_acquire);
    if (st == TransportState::Playing || st == TransportState::FadingIn) {
        transport_.store(TransportState::Paused, std::memory_order_release);
    }
}

void PlaybackItem::resume() {
    if (transport_.load(std::memory_order_acquire) == TransportState::Paused) {
        transport_.store(TransportState::Playing, std::memory_order_release);
    }
}

void PlaybackItem::seek_seconds(double seconds) {
    if (seconds < 0) seconds = 0;
    ma_uint64 frame = static_cast<ma_uint64>(seconds * desc_.mix_sample_rate);
    {
        std::lock_guard lock{decoder_mutex_};
        if (decoder_) {
            const ma_result r = ma_decoder_seek_to_pcm_frame(decoder_.get(), frame);
            if (r != MA_SUCCESS) {
                // Seek failed (e.g. seeking past the true end of a VBR file whose
                // reported duration overshoots the decodable length). Resync the
                // playhead to the decoder's actual cursor so out-point / loop
                // checks and UI reporting don't drift for the rest of the cue.
                ma_uint64 cursor = 0;
                if (ma_decoder_get_cursor_in_pcm_frames(decoder_.get(), &cursor) == MA_SUCCESS)
                    frame = cursor;
            }
        }
        // Store inside the lock so the audio thread can't decode from the new
        // decoder position while still reading the pre-seek playhead value.
        playhead_frames_.store(frame, std::memory_order_release);
        // A seek while stopped is where the next play() should begin.
        if (transport_.load(std::memory_order_acquire) == TransportState::Stopped)
            start_frames_.store(frame, std::memory_order_relaxed);
    }
    if (ltc_) {
        // LTC resyncs lazily inside render_block(), but a hint here keeps the
        // generator's internal frame counter from doing a full rebuild on the
        // first render after a big seek.
        ltc_->reset(std::chrono::nanoseconds{ltc_offset_ns_.load()});
    }
}

void PlaybackItem::set_gain_db(float db, std::chrono::milliseconds ramp) noexcept {
    const float lin = db_to_lin(db);
    gain_target_linear_.store(lin, std::memory_order_release);
    // The ramp length first, then the sequence that tells the audio thread a
    // new ramp starts: it reads the length only after seeing the bump.
    gain_ramp_ms_.store(std::max<long long>(0, ramp.count()), std::memory_order_relaxed);
    gain_seq_.fetch_add(1, std::memory_order_release);
    // Don't disturb an in-flight fade; the fade end-point reflects this value
    // by virtue of being captured on play()/stop(). If we're stopped, snap
    // so the next play() picks up the new value cleanly. While Playing/Paused
    // we leave gain_current_linear_ alone — render_block() smoothly slews it
    // toward the new target (see the no-fade branch there), which removes
    // the audible step on duck-others and on UI fader moves.
    const TransportState st = transport_.load(std::memory_order_acquire);
    if (st == TransportState::Stopped) {
        gain_current_linear_.store(lin, std::memory_order_release);
    }
}

void PlaybackItem::set_envelope(std::unique_ptr<GainEnvelope> env) {
    if (env) {
        env->normalise();
        // An envelope that changes nothing costs the audio thread nothing.
        if (env->empty() || env->is_unity()) env.reset();
    }
    std::lock_guard lk{env_mutex_};
    // Drop what the audio thread parked last time, here on this thread, so it
    // has somewhere to park the one this replaces.
    env_retired_.reset();
    env_incoming_ = std::move(env);
    env_incoming_ready_.store(true, std::memory_order_release);
}

void PlaybackItem::take_incoming_envelope() noexcept {
    if (!env_incoming_ready_.load(std::memory_order_acquire)) return;
    std::unique_lock lk{env_mutex_, std::try_to_lock};
    if (!lk.owns_lock() || env_retired_) return;   // next block, then
    env_retired_ = std::move(env_);
    env_         = std::move(env_incoming_);
    env_incoming_ready_.store(false, std::memory_order_release);
}

void PlaybackItem::set_ltc_enabled(bool enabled) {
    if (enabled == ltc_enabled_atomic_.load()) return;
    {
        std::lock_guard lock{decoder_mutex_};
        if (enabled) {
            if (!ltc_) ltc_ = std::make_unique<LTCGenerator>();
            ltc_->configure(desc_.mix_sample_rate, desc_.ltc_frame_rate,
                            std::chrono::nanoseconds{ltc_offset_ns_.load()});
        }
        desc_.ltc_enabled = enabled;
        ltc_enabled_atomic_.store(enabled, std::memory_order_release);
        resize_meters(file_channels_ + (enabled ? 1u : 0u));
    }
}

void PlaybackItem::set_ltc_frame_rate(LTCFrameRate fr) {
    std::lock_guard lock{decoder_mutex_};
    desc_.ltc_frame_rate = fr;
    if (ltc_) {
        ltc_->configure(desc_.mix_sample_rate, fr,
                        std::chrono::nanoseconds{ltc_offset_ns_.load()});
    }
}

void PlaybackItem::set_ltc_offset(std::chrono::nanoseconds offset) noexcept {
    ltc_offset_ns_.store(offset.count(), std::memory_order_release);
}

void PlaybackItem::set_out_point_seconds(double seconds) noexcept {
    if (seconds <= 0.0) {
        out_point_frames_.store(0, std::memory_order_release);
        return;
    }
    const auto f = static_cast<std::uint64_t>(seconds *
                                              static_cast<double>(desc_.mix_sample_rate));
    out_point_frames_.store(f, std::memory_order_release);
}

void PlaybackItem::set_loop(bool enabled, double in_seconds,
                            double crossfade_seconds) noexcept {
    const auto rate = static_cast<double>(desc_.mix_sample_rate);
    auto in_frames = (in_seconds <= 0.0)
        ? std::uint64_t{0}
        : static_cast<std::uint64_t>(in_seconds * rate);
    // A loop-in point at or past the out-point would make render_block() re-hit
    // the out-point on every block — a rapid Stopped/loop retrigger with silence
    // and high seek churn. Fall back to looping from the start in that case.
    const auto out_pt = out_point_frames_.load(std::memory_order_acquire);
    if (out_pt > 0 && in_frames >= out_pt) in_frames = 0;
    const auto xfade_frames = (crossfade_seconds <= 0.0)
        ? std::uint64_t{0}
        : static_cast<std::uint64_t>(crossfade_seconds * rate);
    loop_in_frames_.store(in_frames, std::memory_order_release);
    loop_xfade_frames_.store(xfade_frames, std::memory_order_release);
    loop_enabled_.store(enabled, std::memory_order_release);

    // Every play calls this with the same values, so only a changed key costs
    // a decode. A head for stale settings is ignored by the audio thread.
    if (enabled && xfade_frames > 0 &&
        (in_frames != head_requested_in_ || out_pt != head_requested_out_ ||
         xfade_frames != head_requested_len_)) {
        head_requested_in_  = in_frames;
        head_requested_out_ = out_pt;
        head_requested_len_ = xfade_frames;
        request_loop_head(in_frames, out_pt, xfade_frames);
    }
}

void PlaybackItem::join_head_job() noexcept {
    head_job_cancel_.store(true, std::memory_order_release);
    if (head_job_.joinable()) {
        try { head_job_.join(); } catch (...) {}
    }
}

void PlaybackItem::request_loop_head(std::uint64_t in_frames, std::uint64_t out_frames,
                                     std::uint64_t req_frames) noexcept {
    try {
        join_head_job();
        {
            // The audio thread parks the head it replaced here; drop it now,
            // on this thread, so the next hand-over has somewhere to put one.
            std::lock_guard lk{head_mutex_};
            head_retired_.reset();
        }
        head_job_cancel_.store(false, std::memory_order_release);
        head_job_ = std::thread([this, path = desc_.file_path, rate = desc_.mix_sample_rate,
                                 in_frames, out_frames, req_frames] {
            // A decoder of our own, configured exactly like the playing one so
            // frame positions agree: same format, same output rate.
            ma_decoder dec;
            ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 0, rate);
#if defined(_WIN32)
            const std::wstring pw = path.wstring();
            if (ma_decoder_init_file_w(pw.c_str(), &cfg, &dec) != MA_SUCCESS) return;
#else
            const std::string ps = path.string();
            if (ma_decoder_init_file(ps.c_str(), &cfg, &dec) != MA_SUCCESS) return;
#endif
            auto head = std::make_unique<LoopHead>();
            ma_uint32 ch = 0;
            ma_decoder_get_data_format(&dec, nullptr, &ch, nullptr, nullptr, 0);
            // The file's length decides where a loop with no out-point turns
            // round. For some formats this is a scan of the whole file, which
            // is exactly why it happens here and not on the audio thread.
            ma_uint64 len = 0;
            ma_decoder_get_length_in_pcm_frames(&dec, &len);
            const std::uint64_t end = out_frames > 0
                ? (len > 0 ? std::min<std::uint64_t>(out_frames, len) : out_frames)
                : len;
            // Half the loop at most, so the head never overlaps the tail.
            const std::uint64_t want = (ch > 0 && end > in_frames)
                ? std::min<std::uint64_t>(req_frames, (end - in_frames) / 2) : 0;
            std::uint64_t got_total = 0;
            if (want > 0 && ma_decoder_seek_to_pcm_frame(&dec, in_frames) == MA_SUCCESS) {
                head->samples.resize(static_cast<std::size_t>(want * ch));
                while (got_total < want && !head_job_cancel_.load(std::memory_order_acquire)) {
                    const ma_uint64 chunk = std::min<std::uint64_t>(4096, want - got_total);
                    ma_uint64 got = 0;
                    const ma_result rv = ma_decoder_read_pcm_frames(
                        &dec, head->samples.data() + got_total * ch, chunk, &got);
                    got_total += got;
                    if (got == 0 || (rv != MA_SUCCESS && rv != MA_AT_END)) break;
                }
            }
            ma_decoder_uninit(&dec);
            if (got_total == 0 || head_job_cancel_.load(std::memory_order_acquire)) {
                if (want == 0)
                    Logger::warn("PlaybackItem[{}] loop crossfade unavailable: the loop "
                                 "length is unknown or too short", desc_.id.value);
                return;
            }
            head->samples.resize(static_cast<std::size_t>(got_total * ch));
            head->in_frames  = in_frames;
            head->out_frames = out_frames;
            head->req_frames = req_frames;
            head->loop_end   = end;
            head->frames     = got_total;
            head->channels   = static_cast<ChannelCount>(ch);
            Logger::info("PlaybackItem[{}] loop crossfade ready ({} ms)", desc_.id.value,
                         got_total * 1000 / std::max<std::uint64_t>(1, rate));
            std::lock_guard lk{head_mutex_};
            head_incoming_ = std::move(head);
            head_incoming_ready_.store(true, std::memory_order_release);
        });
    } catch (...) {
        // No thread, no head: the loop still wraps, just without the blend.
    }
}

std::size_t PlaybackItem::render_loop_block(std::size_t frame_count, bool& decode_error,
                                            std::uint64_t& playhead) noexcept {
    // Take a freshly decoded head, if one is waiting and the previous one has
    // been collected. try_lock only: the job holds the lock for a pointer swap.
    if (head_incoming_ready_.load(std::memory_order_acquire)) {
        std::unique_lock hl{head_mutex_, std::try_to_lock};
        if (hl.owns_lock() && !head_retired_) {
            head_retired_ = std::move(loop_head_);
            loop_head_    = std::move(head_incoming_);
            head_incoming_ready_.store(false, std::memory_order_release);
        }
    }

    const auto in_frames  = loop_in_frames_.load(std::memory_order_acquire);
    const auto out_frames = out_point_frames_.load(std::memory_order_acquire);
    const LoopHead* head = loop_head_.get();
    if (head && (head->in_frames  != in_frames || head->out_frames != out_frames ||
                 head->req_frames != loop_xfade_frames_.load(std::memory_order_acquire) ||
                 head->channels   != file_channels_ || head->frames == 0)) {
        head = nullptr;   // settings moved on since it was decoded
    }
    // Where the loop turns round. The head knows the file's length; without
    // one only an out-point is known ahead of time, and EOF is found by
    // reading into it.
    const std::uint64_t loop_end    = head ? head->loop_end : out_frames;
    const std::uint64_t xfade_start = head ? head->loop_end - head->frames
                                           : ~std::uint64_t{0};
    const std::size_t   ch  = file_channels_;
    Sample* const       buf = interleave_buf_.data();

    std::size_t filled = 0;
    int empty_reads = 0;
    while (filled < frame_count) {
        std::size_t want = frame_count - filled;
        if (loop_end > playhead)
            want = static_cast<std::size_t>(std::min<std::uint64_t>(want, loop_end - playhead));
        ma_uint64 got = 0;
        const ma_result rv = ma_decoder_read_pcm_frames(
            decoder_.get(), buf + filled * ch, static_cast<ma_uint64>(want), &got);
        if (rv != MA_SUCCESS && rv != MA_AT_END) { decode_error = true; break; }

        // Volume automation, at the positions these frames came from. Before
        // the blend: the tail carries its own envelope level into it, and the
        // head (below) carries the level at the in-point side.
        if (env_ && got > 0)
            env_->apply(buf + filled * ch, static_cast<std::size_t>(got), ch, playhead);

        // Tail meets head: equal-power, so the level holds steady through
        // the blend for uncorrelated material (ambiences, beds).
        if (head && got > 0 && playhead + got > xfade_start) {
            const float step = kHalfPi / static_cast<float>(head->frames);
            for (ma_uint64 i = 0; i < got; ++i) {
                const std::uint64_t p = playhead + i;
                if (p < xfade_start || p >= head->loop_end) continue;
                const std::uint64_t k = p - xfade_start;
                const float theta = (static_cast<float>(k) + 0.5f) * step;
                const float g_out = std::cos(theta);
                const float g_in  = std::sin(theta) *
                    (env_ ? env_->gain_at(head->in_frames + k) : 1.0f);
                Sample*       f = buf + (filled + static_cast<std::size_t>(i)) * ch;
                const Sample* h = head->samples.data() + static_cast<std::size_t>(k) * ch;
                for (std::size_t c = 0; c < ch; ++c) f[c] = f[c] * g_out + h[c] * g_in;
            }
        }
        filled   += static_cast<std::size_t>(got);
        playhead += got;

        const bool at_loop_end = (loop_end > 0 && playhead >= loop_end) || got < want;
        if (!at_loop_end) continue;
        // A loop that yields nothing at all (in-point at or past EOF) would
        // spin here; leave the rest of this block silent instead.
        if (got == 0 && ++empty_reads > 1) break;
        // Turn round. After a blend the head has already played the first
        // `frames` after the in-point, so carry on from just past them.
        const std::uint64_t resume = in_frames + (head ? head->frames : 0);
        ma_decoder_seek_to_pcm_frame(decoder_.get(), static_cast<ma_uint64>(resume));
        playhead = resume;
    }
    return filled;
}

bool PlaybackItem::prime(double seconds, double start_seconds) noexcept {
    std::lock_guard lock{decoder_mutex_};
    if (!decoder_ || !decoder_ready_) return false;

    const auto start_frame = (start_seconds <= 0.0)
        ? ma_uint64{0}
        : static_cast<ma_uint64>(start_seconds *
                                 static_cast<double>(desc_.mix_sample_rate));
    if (start_frame > 0) ma_decoder_seek_to_pcm_frame(decoder_.get(), start_frame);

    // Read and discard `seconds` of audio. We only care that the OS file cache
    // and miniaudio's internal demuxer state are warmed up — the data goes
    // nowhere. After the warm read, seek back to start_frame so the first
    // real read during playback returns the correct position.
    const std::size_t frames_per_chunk = 4096;
    const std::size_t frames_total     = static_cast<std::size_t>(
        seconds * static_cast<double>(desc_.mix_sample_rate));
    if (frames_total == 0) {
        if (start_frame > 0) ma_decoder_seek_to_pcm_frame(decoder_.get(), start_frame);
        return true;
    }

    std::vector<float> discard(frames_per_chunk *
                               std::max<std::size_t>(1, file_channels_), 0.0f);

    std::size_t frames_consumed = 0;
    while (frames_consumed < frames_total) {
        const std::size_t to_read = std::min(frames_per_chunk,
                                             frames_total - frames_consumed);
        ma_uint64 got = 0;
        const ma_result rv = ma_decoder_read_pcm_frames(
            decoder_.get(), discard.data(), static_cast<ma_uint64>(to_read), &got);
        if (rv != MA_SUCCESS && rv != MA_AT_END) break;
        if (got == 0) break;
        frames_consumed += static_cast<std::size_t>(got);
        if (rv == MA_AT_END) break;
    }
    // Rewind to start_frame so playback resumes at the expected position.
    ma_decoder_seek_to_pcm_frame(decoder_.get(), start_frame);
    // Resync the engine's playhead counter to match the decoder. Without
    // this, a second play of an item that previously reached EOF would
    // start with playhead_frames_ at the file end — render_block would
    // see new_playhead >= out_point on the very first block and fire a
    // bogus natural-end immediately. The decoder keeps yielding audio
    // (from in_point onward) during the fade, so the symptom is "audio
    // continues playing even though the UI thinks the cue stopped" and
    // the up-next item never triggers because the fade gets clipped.
    playhead_frames_.store(start_frame, std::memory_order_release);
    start_frames_.store(start_frame, std::memory_order_relaxed);
    // Also clear any stale natural-end flags from a prior playthrough so
    // the sequencer doesn't immediately consume one before we even play.
    stopped_naturally_.store(false, std::memory_order_release);
    fading_out_naturally_.store(false, std::memory_order_release);
    return true;
}

// ---------------------------------------------------------------------------

void PlaybackItem::start_fade(float from_lin, float to_lin,
                              std::chrono::milliseconds dur,
                              TransportState during,
                              TransportState after_complete) noexcept {
    const long long duration_samples = std::max<long long>(
        0, static_cast<long long>(dur.count()) *
               static_cast<long long>(desc_.mix_sample_rate) / 1000);

    fade_start_linear_.store(from_lin, std::memory_order_relaxed);
    fade_end_linear_  .store(to_lin,   std::memory_order_relaxed);
    fade_duration_samples_.store(duration_samples, std::memory_order_relaxed);
    fade_elapsed_samples_.store(0, std::memory_order_relaxed);
    gain_current_linear_.store(from_lin, std::memory_order_release);
    transport_.store(during, std::memory_order_release);

    // `after_complete` is intentionally not stored: render_block() derives the
    // post-fade transport purely from `during` (FadingIn → Playing, FadingOut →
    // Stopped). The parameter is kept for call-site readability only. All
    // current callers pass the matching pair, so the two never disagree.
    (void)after_complete;
}

void PlaybackItem::resize_meters(ChannelCount n) {
    source_meters_.resize(n);
    for (ChannelCount i = 0; i < n; ++i) {
        if (!source_meters_[i]) source_meters_[i] = std::make_unique<Meter>();
        source_meters_[i]->configure(desc_.mix_sample_rate, meter_ballistics_);
        source_meters_[i]->set_true_peak_enabled(meter_true_peak_);
        source_meters_[i]->set_loudness_enabled(meter_loudness_);
    }
}

// The three meter setters below iterate source_meters_, which resize_meters()
// (called from load()/set_ltc_enabled() under decoder_mutex_) can reallocate.
// Take the same lock so a concurrent reload/LTC-toggle can't invalidate the
// vector mid-iteration.
void PlaybackItem::set_meter_ballistics(const MeterBallistics& b) noexcept {
    std::lock_guard lock{decoder_mutex_};
    meter_ballistics_ = b;
    for (auto& m : source_meters_) {
        if (m) m->configure(desc_.mix_sample_rate, b);
    }
}

void PlaybackItem::set_true_peak_metering(bool enabled) noexcept {
    std::lock_guard lock{decoder_mutex_};
    meter_true_peak_ = enabled;
    for (auto& m : source_meters_) {
        if (m) m->set_true_peak_enabled(enabled);
    }
}

void PlaybackItem::set_loudness_metering(bool enabled) noexcept {
    std::lock_guard lock{decoder_mutex_};
    meter_loudness_ = enabled;
    for (auto& m : source_meters_) {
        if (m) m->set_loudness_enabled(enabled);
    }
}

// ---------------------------------------------------------------------------

std::size_t PlaybackItem::render_block(Sample* const* out_channel_buffers,
                                       ChannelCount   out_channel_count,
                                       std::size_t    frame_count) noexcept {
    // Silence first so early-outs leave well-defined buffers behind.
    for (ChannelCount c = 0; c < out_channel_count; ++c) {
        std::memset(out_channel_buffers[c], 0, frame_count * sizeof(Sample));
    }

    // Pick up a new automation envelope even while stopped, so the first block
    // of the next play already has it.
    take_incoming_envelope();

    const TransportState st = transport_.load(std::memory_order_acquire);
    if (st == TransportState::Stopped) {
        // A level ramp belongs to the play it started in. One left unfinished
        // by a stop (a 5 s duck release cut a second in) must not carry on
        // when the cue is next fired: play() sets the gain to its target, and a
        // stale ramp would drag it back down and glide up again (F-06). Every
        // request made up to now is settled; the next play starts clean.
        ramp_active_   = false;
        ramp_seen_seq_ = gain_seq_.load(std::memory_order_acquire);
        play_seen_seq_ = play_seq_.load(std::memory_order_acquire);
        return 0;
    }
    // A play this thread never saw start from Stopped (stop and play inside
    // one block): the previous play's ramp ends here as well (N-S7).
    if (const auto ps = play_seq_.load(std::memory_order_acquire); ps != play_seen_seq_) {
        play_seen_seq_ = ps;
        ramp_active_   = false;
        ramp_seen_seq_ = play_gain_seq_.load(std::memory_order_acquire);
    }
    if (st == TransportState::Paused) return 0;
    if (!decoder_ready_) return 0;

    // Try-lock the decoder. If the control thread is currently swapping the
    // decoder (load/unload/seek), we silently skip this block — we never
    // block the audio thread.
    std::unique_lock<std::mutex> lock{decoder_mutex_, std::try_to_lock};
    if (!lock.owns_lock() || !decoder_) return 0;

    // ---- Decode interleaved file audio ----
    // interleave_buf_ is pre-sized in load(); the resize here is only a fallback
    // for a larger-than-configured block. We hold decoder_mutex_, so this can't
    // race load()/resize_meters().
    const std::size_t needed = frame_count * static_cast<std::size_t>(file_channels_);
    if (interleave_buf_.size() < needed) interleave_buf_.resize(needed);

    // A looping cue fills the whole block, turning round at the loop end
    // inside it; everything else reads once and lets the end-of-file logic
    // below decide what happens next.
    const bool looping = loop_enabled_.load(std::memory_order_acquire);
    std::uint64_t loop_playhead = playhead_frames_.load(std::memory_order_relaxed);
    ma_uint64 frames_read = 0;
    ma_result rv = MA_SUCCESS;
    if (looping) {
        bool err = false;
        frames_read = render_loop_block(frame_count, err, loop_playhead);
        if (err) decode_error_.store(true, std::memory_order_relaxed);
    } else {
        rv = ma_decoder_read_pcm_frames(
            decoder_.get(),
            interleave_buf_.data(),
            static_cast<ma_uint64>(frame_count),
            &frames_read);
        if (rv != MA_SUCCESS && rv != MA_AT_END) {
            // Unexpected decoder error mid-playback (distinct from clean EOF, which
            // is MA_AT_END). Flag it so the control thread can surface a "file
            // dropped out" warning; no logging on the audio path.
            frames_read = 0;
            decode_error_.store(true, std::memory_order_relaxed);
        }
        // Volume automation: these frames start where the playhead was. (A
        // looping cue applied it chunk by chunk inside render_loop_block.)
        if (env_ && frames_read > 0)
            env_->apply(interleave_buf_.data(), static_cast<std::size_t>(frames_read),
                        file_channels_, loop_playhead);
    }

    deinterleave_to(interleave_buf_.data(),
                    static_cast<std::size_t>(frames_read),
                    file_channels_,
                    out_channel_buffers,
                    std::min<ChannelCount>(out_channel_count, file_channels_));

    // ---- LTC virtual channel ----
    const bool ltc_on = ltc_enabled_atomic_.load(std::memory_order_acquire);
    if (ltc_on && ltc_ && out_channel_count > file_channels_) {
        const long long playhead_frames =
            static_cast<long long>(playhead_frames_.load(std::memory_order_relaxed));
        const auto playhead_ns = std::chrono::nanoseconds{
            playhead_frames * 1'000'000'000LL / static_cast<long long>(desc_.mix_sample_rate)};
        // Refresh offset in case the control thread changed it. Use set_offset()
        // — NOT configure() — so we don't reset the encoder state every block
        // (that would force polarity back to +1 each block and corrupt the
        // biphase-mark signal). Sample-rate / frame-rate / enable changes go
        // through configure() from their dedicated setters instead.
        ltc_->set_offset(
            std::chrono::nanoseconds{ltc_offset_ns_.load(std::memory_order_acquire)});
        ltc_->render_block(out_channel_buffers[file_channels_], frame_count, playhead_ns);
    }

    // ---- Per-item gain + fade envelope ----
    // Compute the gain sample-by-sample. We keep the math simple: linear ramp.
    float gain_now = gain_current_linear_.load(std::memory_order_acquire);
    float gain_end = gain_now;
    bool  fade_active = (st == TransportState::FadingIn) || (st == TransportState::FadingOut);
    long long fade_total   = fade_duration_samples_.load(std::memory_order_relaxed);
    long long fade_elapsed = fade_elapsed_samples_.load(std::memory_order_relaxed);
    const float fade_from  = fade_start_linear_.load(std::memory_order_relaxed);
    const float fade_to    = fade_end_linear_.load(std::memory_order_relaxed);

    if (fade_active && fade_total > 0) {
        // A fade owns the gain. A ramp that was running when it began is over
        // (the fade ends on the target); a level request made during the fade
        // stays pending in gain_seq_ and ramps with its own length afterwards.
        ramp_active_ = false;
        const long long advance = static_cast<long long>(frame_count);
        const long long new_elapsed = std::min<long long>(fade_elapsed + advance, fade_total);
        const float t_start = static_cast<float>(fade_elapsed) / static_cast<float>(fade_total);
        const float t_end   = static_cast<float>(new_elapsed)  / static_cast<float>(fade_total);
        gain_now = fade_from + (fade_to - fade_from) * t_start;
        gain_end = fade_from + (fade_to - fade_from) * t_end;

        fade_elapsed_samples_.store(new_elapsed, std::memory_order_relaxed);
        if (new_elapsed >= fade_total) {
            gain_current_linear_.store(fade_to, std::memory_order_release);
            // Transition state machine. Only from the state this block began
            // in: a Stop pressed as a fade-in ends, or a GO as a fade-out ends,
            // has already moved it on and must not be overwritten.
            TransportState was = st;
            if (st == TransportState::FadingIn) {
                transport_.compare_exchange_strong(was, TransportState::Playing,
                                                   std::memory_order_acq_rel);
            } else {  // FadingOut
                // Before the transport: the sequencer reads them the other way.
                fade_out_completed_.store(true, std::memory_order_release);
                if (transport_.compare_exchange_strong(was, TransportState::Stopped,
                                                       std::memory_order_acq_rel)) {
                    // If this fade was triggered by natural EOF/out-point,
                    // signal the sequencer so it can auto-advance.
                    if (fading_out_naturally_.exchange(false, std::memory_order_acq_rel)) {
                        stopped_naturally_.store(true, std::memory_order_release);
                    }
                } else {
                    fade_out_completed_.store(false, std::memory_order_release);
                }
            }
        } else {
            gain_current_linear_.store(gain_end, std::memory_order_release);
        }
    } else {
        // No fade active. A level change (set_gain_db: a duck, its release, a
        // UI fader move) ramps from wherever the gain is now to the new target
        // over the length the caller asked for (#78), linearly in dB so a long
        // duck sounds like a steady fade rather than one that drops away at the
        // end. The ramp's progress lives on this thread only.
        // The sequence first: set_gain_db() writes the target before it bumps
        // the sequence, so a sequence seen here comes with its own target.
        const std::uint32_t seq = gain_seq_.load(std::memory_order_acquire);
        const float target = gain_target_linear_.load(std::memory_order_acquire);
        if (seq != ramp_seen_seq_ || (!ramp_active_ && target != gain_now) ||
            (ramp_active_ && target != ramp_to_lin_)) {
            // A new request uses its own length. A target that moved without
            // one (a fade ending short of it, a stop_now() snap) gets the
            // default, which is what used to happen for every change.
            const long long ms = (seq != ramp_seen_seq_)
                ? gain_ramp_ms_.load(std::memory_order_relaxed)
                : kDefaultGainRamp.count();
            ramp_seen_seq_ = seq;
            ramp_from_lin_ = gain_now;
            ramp_to_lin_   = target;
            ramp_total_    = std::max<long long>(1,
                static_cast<long long>(desc_.mix_sample_rate) * ms / 1000);
            ramp_elapsed_  = 0;
            ramp_active_   = (target != gain_now);
        }
        if (ramp_active_) {
            ramp_elapsed_ = std::min<long long>(
                ramp_elapsed_ + static_cast<long long>(frame_count), ramp_total_);
            if (ramp_elapsed_ >= ramp_total_) {
                gain_end     = ramp_to_lin_;
                ramp_active_ = false;
            } else {
                // dB interpolation, with silence held at -80 dB so a ramp to or
                // from nothing still has a shape; the end points stay exact.
                constexpr float kFloorDb = -80.0f;
                const auto to_db = [](float lin) {
                    return lin <= 1e-4f ? kFloorDb : 20.0f * std::log10(lin);
                };
                const float from_db = to_db(ramp_from_lin_);
                const float to_db_v = to_db(ramp_to_lin_);
                const float t = static_cast<float>(ramp_elapsed_) /
                                static_cast<float>(ramp_total_);
                gain_end = std::pow(10.0f, (from_db + (to_db_v - from_db) * t) / 20.0f);
            }
            gain_current_linear_.store(gain_end, std::memory_order_release);
        }
    }

    // Apply linear gain ramp across the block. Per-sample cosine would be
    // smoother but per-block linear is inaudible at the fade durations we use
    // and saves CPU.
    if (frames_read > 0) {
        for (ChannelCount c = 0; c < std::min<ChannelCount>(out_channel_count, file_channels_); ++c) {
            Sample* buf = out_channel_buffers[c];
            const std::size_t n = static_cast<std::size_t>(frames_read);
            if (n == 0) continue;
            const float dg = (gain_end - gain_now) / static_cast<float>(std::max<std::size_t>(n, 1));
            float g = gain_now;
            for (std::size_t i = 0; i < n; ++i) {
                buf[i] *= g;
                g += dg;
            }
        }
    }
    // Apply gain to LTC channel too (so item fade affects LTC level uniformly).
    if (ltc_on && out_channel_count > file_channels_) {
        Sample* buf = out_channel_buffers[file_channels_];
        const std::size_t n = frame_count;
        const float dg = (gain_end - gain_now) / static_cast<float>(std::max<std::size_t>(n, 1));
        float g = gain_now;
        for (std::size_t i = 0; i < n; ++i) {
            buf[i] *= g;
            g += dg;
        }
    }

    // ---- Update per-source-channel meters ----
    const ChannelCount meter_n = std::min<ChannelCount>(out_channel_count,
                                                       source_channel_count());
    for (ChannelCount c = 0; c < meter_n; ++c) {
        if (c < source_meters_.size() && source_meters_[c]) {
            source_meters_[c]->push_block(out_channel_buffers[c], frame_count);
        }
    }

    // ---- Advance playhead, handle EOF + soft out-point ----
    if (looping) {
        // render_loop_block already turned round wherever it had to.
        playhead_frames_.store(loop_playhead, std::memory_order_relaxed);
        return static_cast<std::size_t>(frames_read);
    }
    const std::uint64_t new_playhead = playhead_frames_.fetch_add(
        frames_read, std::memory_order_relaxed) + frames_read;

    const std::uint64_t out_point = out_point_frames_.load(std::memory_order_acquire);
    const bool hit_out_point = (out_point > 0) && (new_playhead >= out_point);

    if (rv == MA_AT_END || frames_read < frame_count || hit_out_point) {
        // Seamless loop: seek the decoder back to the in-point and reset the
        // playhead counter. Transport stays Playing — so the broadcast thread
        // never sees a transient Stopped edge mid-loop, which would otherwise
        // cause the client UI to drop the cue from "currently playing" and grey
        // out its stop button for the duration of the gap.
        if (loop_enabled_.load(std::memory_order_acquire)) {
            const auto in_frame = loop_in_frames_.load(std::memory_order_acquire);
            ma_decoder_seek_to_pcm_frame(decoder_.get(), static_cast<ma_uint64>(in_frame));
            playhead_frames_.store(in_frame, std::memory_order_release);
            // Don't enter FadingOut; the cue is still playing.
        } else {
            // Natural end-of-file, soft out-point, or short read all route through
            // the same fade-out logic so transport semantics are consistent
            // regardless of how playback terminated.
            //
            // Arm this ONLY from an actively-playing state. Re-entering from
            // FadingOut would restart an in-flight fade; re-entering from Stopped
            // is the real hazard: when a crossfade (or stop-fade) completes the
            // fade envelope sets transport=Stopped, and if the playhead is already
            // at/past a soft out-point that sits *before* end-of-file,
            // hit_out_point stays true on every subsequent block — so we would
            // restart the fade-out immediately, producing an endless
            // FadingOut⇄Stopped oscillation. A crossfaded-out cue is no longer
            // tracked by the sequencer, so nothing calls engine stop() to reset
            // the playhead and break it; the cue never settles to Stopped and the
            // client keeps showing it as playing.
            const auto cur = transport_.load(std::memory_order_acquire);
            if (cur == TransportState::Playing || cur == TransportState::FadingIn) {
                fading_out_naturally_.store(true, std::memory_order_release);
                const auto fade = std::chrono::milliseconds{
                    fade_out_ms_.load(std::memory_order_acquire)};
                if (fade.count() > 0) {
                    start_fade(gain_current_linear_.load(), 0.0f, fade,
                               TransportState::FadingOut, TransportState::Stopped);
                } else {
                    fading_out_naturally_.store(false, std::memory_order_release);
                    stopped_naturally_.store(true, std::memory_order_release);
                    transport_.store(TransportState::Stopped, std::memory_order_release);
                }
            }
        }
    }

    return static_cast<std::size_t>(frames_read);
}

bool PlaybackItem::take_natural_end() noexcept {
    return stopped_naturally_.exchange(false, std::memory_order_acq_rel);
}

float PlaybackItem::gain_db() const noexcept {
    const float lin = gain_target_linear_.load(std::memory_order_acquire);
    if (lin <= 0.0f) return -120.0f;
    return 20.0f * std::log10(lin);
}

void PlaybackItem::stop_with_fade(std::chrono::milliseconds dur) {
    const TransportState st = transport_.load(std::memory_order_acquire);
    if (st == TransportState::Stopped || st == TransportState::FadingOut) return;
    // Not a natural end — don't set fading_out_naturally_ so the sequencer
    // won't auto-advance on this particular fade completion.
    if (dur.count() > 0) {
        start_fade(gain_current_linear_.load(), 0.0f, dur,
                   TransportState::FadingOut, TransportState::Stopped);
    } else {
        stop_now();
    }
}

} // namespace liveplay::audio
