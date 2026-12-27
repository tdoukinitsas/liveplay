// ============================================================================
// liveplay/audio/playback_item.hpp
// ----------------------------------------------------------------------------
// A single live cue instance — Tier 1 of the mixer tree.
//
// Each PlaybackItem owns:
//   * Its own ma_decoder (independent state per cue, even when two cues load
//     the same file — solves the LivePlay 1.x state-sharing bug)
//   * Per-item linear gain + fade envelope (in/out)
//   * Transport state (Stopped / Playing / FadingOut / Paused)
//   * An optional LTCGenerator that occupies a synthetic source channel
//     appended after the file's real channels
//   * A per-source-channel Meter
//
// Public mutators are control-thread safe (atomics + mutex for the decoder).
// render_block() is audio-thread-only.
//
// Manual-stop fade contract:
//   stop()        → if the manual-stop fade is non-zero, transition into
//                   FadingOut for that duration, then Stopped.
//   stop(dur)     → the same, over an explicit duration (Stop All, a caller's
//                   fade_ms, "stop-all" ducking).
//   stop_now()    → immediate stop, ignoring fade duration (panic button).
//   master_stop() → goes through stop() (so fades are honoured).
//   natural end-of-file → also funnels through stop() with the fade.
//   ⇒ all three paths converge on the same envelope code → guaranteed
//     consistent behaviour, fixing the 1.x "fade only on natural end" gap.
// ============================================================================
#pragma once

#include "liveplay/audio/gain_envelope.hpp"
#include "liveplay/audio/ltc_generator.hpp"
#include "liveplay/audio/meter.hpp"
#include "liveplay/audio/types.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Forward-declare to keep miniaudio.h out of this public header.
struct ma_decoder;

namespace liveplay::audio {

// How much audio prime() reads and discards to warm a decoder before its cue is
// ever fired. Long enough that the first read during real playback comes from
// the OS file cache instead of the disk — the dominant cause of crackling at
// the start of a cue — and short enough that priming a cart of hundreds does
// not stall a project load.
//
// One owner. Every caller took its own copy of the literal, which is how a
// value like this quietly becomes two values: the number is a judgement about
// disk latency, and a judgement revised in five places out of six is worse than
// the one that was never revised at all.
inline constexpr double kPrimeSeconds = 2.0;

enum class TransportState : std::uint8_t {
    Stopped     = 0,
    Playing     = 1,
    FadingIn    = 2,
    FadingOut   = 3,
    Paused      = 4,
};

struct PlaybackItemDesc {
    CueId                    id;
    std::filesystem::path    file_path;
    SampleRate               mix_sample_rate = kDefaultMixSampleRate;
    FrameCount               render_block    = kDefaultRenderBlock;

    // Default channel count emitted by the decoder when the file doesn't
    // declare one we recognise. 2 (stereo) covers ~all real-world cues.
    ChannelCount             fallback_channels = 2;

    // Per-cue fade durations (0 ms = instant).
    std::chrono::milliseconds fade_in_duration  {0};
    std::chrono::milliseconds fade_out_duration {0};

    // LTC: nullopt = no LTC on this cue. When set, the LTCGenerator's mono
    // output is appended as an extra source channel after the file's
    // channels — index = file_channels (0-based).
    bool                      ltc_enabled = false;
    LTCFrameRate              ltc_frame_rate = LTCFrameRate::Fps30;
    std::chrono::nanoseconds  ltc_offset    {0};
};

// Statistics that the control thread can read for UI / debugging.
struct PlaybackItemStats {
    TransportState  transport      = TransportState::Stopped;
    FrameCount      playhead_frame = 0;
    double          playhead_seconds = 0.0;
    ChannelCount    source_channels = 0;     // including LTC if enabled
    bool            file_loaded     = false;
    bool            at_end          = false;
};

class PlaybackItem {
public:
    explicit PlaybackItem(PlaybackItemDesc desc);
    ~PlaybackItem();

    PlaybackItem(const PlaybackItem&) = delete;
    PlaybackItem& operator=(const PlaybackItem&) = delete;

    // Open the decoder. Returns false on failure (file missing, format
    // unsupported, etc.). Idempotent — calling twice is allowed but rebuilds
    // the decoder.
    bool load();

    // Close the decoder and free its memory. Stops playback first.
    void unload();

    // ---- Transport (control thread) --------------------------------------
    // From Stopped, play() always starts at the start frame (the in-point
    // prime() or a stopped-state seek recorded), never wherever a fade-out or
    // a natural end left the decoder — a bare engine play() of a cue that had
    // run to its end used to resume at EOF, i.e. play silence (issue #65).
    void play();
    void stop();                                  // honours the manual-stop fade
    void stop(std::chrono::milliseconds dur);     // explicit fade, 0 = cut
    void stop_now();                              // hard stop, ignores fade
    void pause();
    void resume();
    void seek_seconds(double seconds);

    // ---- Mutators --------------------------------------------------------
    // The default ramp any level change takes while playing: long enough that
    // a fader move or a duck never clicks, short enough to feel immediate.
    static constexpr std::chrono::milliseconds kDefaultGainRamp{50};
    // Set the item's level. While playing, the cue moves from where it is now
    // to `db` over `ramp`, linearly in dB (#78: a duck's attack / release).
    // Stopped, it simply takes the new level for the next play.
    void set_gain_db(float db, std::chrono::milliseconds ramp = kDefaultGainRamp) noexcept;
    // Volume automation (on top of the gain above). Empty / nullptr = none.
    // Keyframe frames are source-file positions at the mix rate. Safe while
    // playing: the audio thread picks the new envelope up at its next block.
    void set_envelope(std::unique_ptr<GainEnvelope> env);
    // Fade durations are mirrored into atomics so the audio thread can read the
    // fade-out length without racing these control-thread writes (desc_ keeps a
    // copy for serialization and control-thread reads).
    void set_fade_in (std::chrono::milliseconds d) noexcept {
        desc_.fade_in_duration  = d;
        fade_in_ms_.store(d.count(), std::memory_order_release);
    }
    // The fade applied when the cue reaches EOF / its out-point. Also resets
    // the manual-stop fade to the same value, so a caller that only knows one
    // fade-out gets it everywhere; set_stop_fade() afterwards to separate them.
    void set_fade_out(std::chrono::milliseconds d) noexcept {
        desc_.fade_out_duration = d;
        fade_out_ms_.store(d.count(), std::memory_order_release);
        stop_fade_ms_.store(d.count(), std::memory_order_release);
    }
    // The fade stop() uses — the operator's Stop button, per cue.
    void set_stop_fade(std::chrono::milliseconds d) noexcept {
        stop_fade_ms_.store(d.count(), std::memory_order_release);
    }
    std::chrono::milliseconds stop_fade() const noexcept {
        return std::chrono::milliseconds{stop_fade_ms_.load(std::memory_order_acquire)};
    }
    void set_ltc_enabled(bool enabled);
    void set_ltc_frame_rate(LTCFrameRate fr);
    void set_ltc_offset(std::chrono::nanoseconds offset) noexcept;

    // Retune source-meter ballistics (applies to existing meters immediately
    // and to any meters created later, e.g. after an LTC channel-count
    // change). Safe mid-playback.
    void set_meter_ballistics(const MeterBallistics& b) noexcept;

    // Toggle 4× oversampled true-peak detection on the source meters (same
    // apply-now-and-to-future-meters semantics as set_meter_ballistics).
    void set_true_peak_metering(bool enabled) noexcept;

    // Toggle K-weighted loudness on the source meters (same semantics).
    void set_loudness_metering(bool enabled) noexcept;

    // Configure a soft end-of-playback point in seconds (the item's "out
    // point"). When the playhead reaches this frame, the same code path as
    // natural EOF runs — stop() honours fade_out_duration. Pass <= 0 to
    // disable (play to natural EOF). Safe to set while playing.
    void set_out_point_seconds(double seconds) noexcept;

    // Enable/disable seamless looping. When enabled, reaching EOF / out-point
    // seeks the decoder back to `in_seconds` and continues playing without
    // transitioning to FadingOut/Stopped — so the broadcast loop never emits a
    // transient "Stopped" cue_state edge mid-loop and the client UI keeps the
    // cue visible the whole time. The block that crosses the loop point is
    // filled from the in-point, so there is no gap at the seam. Safe to call
    // while playing.
    //
    // `crossfade_seconds` > 0 makes the loop fade back into itself (#56): the
    // last N seconds before the loop end are blended, equal-power, with the
    // first N after the in-point, then playback carries on from in + N. N is
    // capped at half the loop. The head is decoded on a background job with a
    // decoder of its own — never on the audio thread, never disturbing the
    // playing decoder — and until it arrives the loop wraps without a blend.
    void set_loop(bool enabled, double in_seconds = 0.0,
                  double crossfade_seconds = 0.0) noexcept;

    // Returns true (and clears the flag) if this item finished playing
    // naturally (reached EOF or out-point, including any configured
    // fade-out). Returns false if the item was explicitly stopped or
    // hasn't stopped yet. Called by the ProjectState sequencer thread.
    bool take_natural_end() noexcept;
    // True once (then cleared) when a fade-out this item ran itself reached
    // silence, as opposed to being cut short by stop_now() (Stop All, a
    // panic, another cue's stop-all ducking). The sequencer's end stop-fade
    // only fires the end behaviour on one that finished.
    bool take_fade_out_completed() noexcept {
        return fade_out_completed_.exchange(false, std::memory_order_acq_rel);
    }

    // True while this play is ending, or has ended, because something asked it
    // to stop (Stop, Stop All, a stop trigger) rather than by reaching its end
    // or being crossfaded out. Clients need the difference: "cue to continue"
    // starts the next cue when a pass finishes, and must not when it is stopped.
    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_requested_.load(std::memory_order_acquire);
    }

    // Current target gain in dB. Used by the sequencer to snapshot a
    // cue's gain before ducking so it can be restored afterward.
    float gain_db() const noexcept;

    // Fade out over `dur` and stop, without modifying the stored
    // fade_out_duration. Used by the crossfade and stop-fade sequencer
    // so these fades don't disturb the "explicit-stop" fade setting.
    void stop_with_fade(std::chrono::milliseconds dur);

    // Pre-warm the decoder by reading and discarding `seconds` of audio
    // starting from `start_seconds`, then leaving the decoder cursor at
    // `start_seconds` (so a subsequent play() returns to the same point).
    // This populates the OS file cache and primes the decoder's internal
    // state so the *first* read during actual playback doesn't block on
    // disk I/O — the dominant cause of crackling at the start of a cue.
    // Returns true on success, false if the decoder isn't ready. Safe to
    // call while NOT playing; should not be called concurrently with
    // playback (it holds the decoder mutex).
    bool prime(double seconds = kPrimeSeconds, double start_seconds = 0.0) noexcept;

    // ---- Introspection ---------------------------------------------------
    const CueId&     id() const noexcept                  { return desc_.id; }
    const PlaybackItemDesc& desc() const noexcept         { return desc_; }
    ChannelCount     source_channel_count() const noexcept;  // includes LTC if enabled
    PlaybackItemStats stats() const noexcept;

    // True if the decoder returned an unexpected error mid-playback (i.e. not a
    // clean end-of-file) since the flag was last cleared — e.g. a file dropping
    // off a flaky network/USB drive. Lets the control thread surface a warning
    // without any logging on the audio path. clear_decode_error() resets it.
    bool had_decode_error() const noexcept {
        return decode_error_.load(std::memory_order_relaxed);
    }
    void clear_decode_error() noexcept {
        decode_error_.store(false, std::memory_order_relaxed);
    }

    MeterSnapshot source_meter(ChannelIndex ch) const noexcept;
    // Consuming read (resets the channel's max-since-read). Broadcaster only.
    MeterSnapshot source_meter_consume(ChannelIndex ch) noexcept;

    // ---- Audio thread ----------------------------------------------------
    // Render `frame_count` frames into `out` (deinterleaved per source channel).
    // `out` must point at an array of `source_channel_count()` channel pointers,
    // each at least `frame_count` Samples long. The engine pre-allocates these
    // buffers and reuses them.
    //
    // Returns the number of frames actually written. May be less than
    // frame_count when end-of-file is reached this block; the rest is silenced
    // and the transport transitions to Stopped (via the fade pathway).
    std::size_t render_block(Sample* const* out_channel_buffers,
                             ChannelCount   out_channel_count,
                             std::size_t    frame_count) noexcept;

private:
    PlaybackItemDesc desc_;

    // Owned decoder. Pointer because miniaudio types stay out of this header.
    // Protected by decoder_mutex_ for load/unload/seek; the audio thread
    // grabs a try_lock and falls back to silence on contention (rare).
    std::unique_ptr<ma_decoder> decoder_;
    std::mutex                  decoder_mutex_;
    std::atomic<bool>           decoder_ready_{false};
    ChannelCount                file_channels_ = 0;

    // Interleaved decode staging buffer. Sized in load(); only touched inside
    // the decoder_mutex_-guarded region of render_block(), so keeping it as a
    // member (rather than a thread_local that reallocates on the audio thread's
    // first block) moves the allocation to load() on the control thread.
    std::vector<Sample>         interleave_buf_;

    // Transport + gain state (hot atomics).
    std::atomic<TransportState> transport_{TransportState::Stopped};
    std::atomic<float>          gain_target_linear_{1.0f};
    std::atomic<float>          gain_current_linear_{1.0f};     // smoothed

    // Per-block fade state (active when transport_ == FadingIn or FadingOut).
    std::atomic<float>          fade_start_linear_{0.0f};
    std::atomic<float>          fade_end_linear_{1.0f};
    std::atomic<long long>      fade_duration_samples_{0};
    std::atomic<long long>      fade_elapsed_samples_{0};

    // Atomic mirrors of desc_.fade_in/out_duration (in ms) for lock-free reads
    // from the audio thread. Written by set_fade_in()/set_fade_out().
    std::atomic<long long>      fade_in_ms_{0};
    std::atomic<long long>      fade_out_ms_{0};
    // Manual-stop fade (stop()). Control-thread only, atomic for symmetry.
    std::atomic<long long>      stop_fade_ms_{0};

    // set_gain_db()'s ramp request: the control thread writes the length and
    // bumps the sequence; the audio thread notices the new sequence and starts
    // a ramp from wherever the gain is. The ramp's progress is audio-thread
    // only (no atomics needed), which is why it is not in the fade state above.
    std::atomic<long long>      gain_ramp_ms_{kDefaultGainRamp.count()};
    std::atomic<std::uint32_t>  gain_seq_{0};
    std::uint32_t               ramp_seen_seq_ = 0;
    bool                        ramp_active_   = false;
    // Each play() bumps play_seq_, after recording which ramp requests came
    // before it (play_gain_seq_). The audio thread drops a ramp left over
    // from the previous play even when it never saw the cue Stopped in
    // between (a stop and a play inside one block, N-S7); requests made after
    // the play still ramp.
    std::atomic<std::uint32_t>  play_seq_{0};
    std::atomic<std::uint32_t>  play_gain_seq_{0};
    std::uint32_t               play_seen_seq_ = 0;
    float                       ramp_from_lin_ = 1.0f;
    float                       ramp_to_lin_   = 1.0f;
    long long                   ramp_total_    = 0;
    long long                   ramp_elapsed_  = 0;

    // Volume automation. env_ belongs to the audio thread; set_envelope()
    // hands a new one over through the mailbox, exactly like the loop head:
    // the audio thread only try_locks, never frees (the envelope it replaces
    // goes to env_retired_, dropped by the control thread on the next set).
    std::unique_ptr<GainEnvelope> env_;
    std::mutex                    env_mutex_;
    std::unique_ptr<GainEnvelope> env_incoming_;
    std::unique_ptr<GainEnvelope> env_retired_;
    std::atomic<bool>             env_incoming_ready_{false};

    // Set by render_block() on an unexpected decoder error (see had_decode_error).
    std::atomic<bool>           decode_error_{false};

    // Playhead in mix-rate frames. Audio thread is the only writer.
    std::atomic<std::uint64_t>  playhead_frames_{0};

    // Where play() from Stopped begins: prime()'s start, or a seek made while
    // stopped. Control thread only.
    std::atomic<std::uint64_t>  start_frames_{0};

    // Out-point: when playhead_frames_ reaches this value, render_block
    // triggers the natural-EOF code path (fade-out then Stopped). 0 disables
    // (play to file end).
    std::atomic<std::uint64_t>  out_point_frames_{0};

    // Seamless-loop state: when loop_enabled_ is true, hitting EOF / out-point
    // inside render_block() seeks the decoder back to loop_in_frames_ and
    // continues playing instead of fading out. Owned by the control thread for
    // writes, read by the audio thread per block.
    std::atomic<bool>           loop_enabled_{false};
    std::atomic<std::uint64_t>  loop_in_frames_{0};
    std::atomic<std::uint64_t>  loop_xfade_frames_{0};   // requested length

    // Loop crossfade head: the audio just after the loop-in, decoded ahead of
    // time. A head is only used while its key (in, out-point, requested
    // length) still matches the live settings; a stale one is ignored.
    struct LoopHead {
        std::uint64_t in_frames  = 0;   // key
        std::uint64_t out_frames = 0;   // key: out-point clamped against, 0 = EOF
        std::uint64_t req_frames = 0;   // key
        std::uint64_t loop_end   = 0;   // out-point, else the file's length
        std::uint64_t frames     = 0;   // actual blend length
        ChannelCount  channels   = 0;
        std::vector<Sample> samples;    // interleaved, frames x channels
    };
    // Owned by the audio thread (touched only inside render_block).
    std::unique_ptr<LoopHead>   loop_head_;
    // Mailbox between the head job and the audio thread. The audio thread only
    // ever try_locks head_mutex_, and never frees a head: the one it replaces
    // goes to head_retired_ for the control thread to drop.
    std::mutex                  head_mutex_;
    std::unique_ptr<LoopHead>   head_incoming_;
    std::unique_ptr<LoopHead>   head_retired_;
    std::atomic<bool>           head_incoming_ready_{false};
    std::thread                 head_job_;
    std::atomic<bool>           head_job_cancel_{false};
    // Control thread: the key of the last head requested, so a repeated
    // set_loop() with unchanged settings (every play) starts no new job.
    std::uint64_t               head_requested_in_  = ~std::uint64_t{0};
    std::uint64_t               head_requested_out_ = 0;
    std::uint64_t               head_requested_len_ = 0;

    // Set to true inside render_block() when the natural-end fade-out
    // starts (EOF or out-point triggered). Cleared on explicit stop().
    // When the FadingOut→Stopped transition completes, stopped_naturally_
    // is set and this flag is cleared.
    std::atomic<bool> fading_out_naturally_{false};
    // Set to true when a naturally-initiated fade-out finishes (transport
    // becomes Stopped). Cleared by take_natural_end() or play().
    std::atomic<bool> stopped_naturally_{false};
    // See take_fade_out_completed(). Set by render_block(), cleared by play()
    // and stop_now().
    std::atomic<bool> fade_out_completed_{false};
    // See stop_requested(). Set by stop(), cleared by play().
    std::atomic<bool> stop_requested_{false};

    // LTC generator (optional). Built fresh whenever LTC config changes.
    std::unique_ptr<LTCGenerator> ltc_;
    std::atomic<bool>             ltc_enabled_atomic_{false};
    // Atomic offset so set_ltc_offset() can be called while playing without
    // touching the LTCGenerator from the control thread.
    std::atomic<long long>        ltc_offset_ns_{0};

    // Per-source-channel meters (including LTC if enabled). Sized at load().
    std::vector<std::unique_ptr<Meter>> source_meters_;
    // Current ballistics + feature flags — applied by resize_meters() so
    // meters created after a channel-count change inherit the project
    // settings.
    MeterBallistics meter_ballistics_{};
    bool            meter_true_peak_ = false;
    bool            meter_loudness_  = false;

    // Helpers ----------------------------------------------------------
    void start_fade(float from_lin, float to_lin, std::chrono::milliseconds dur,
                    TransportState during, TransportState after_complete) noexcept;
    void resize_meters(ChannelCount n);
    // Audio thread: take a newly set envelope, if one is waiting.
    void take_incoming_envelope() noexcept;
    void join_head_job() noexcept;
    void request_loop_head(std::uint64_t in_frames, std::uint64_t out_frames,
                           std::uint64_t req_frames) noexcept;
    // Audio thread: fill `frame_count` frames of interleave_buf_ for a looping
    // cue, wrapping (and blending, when a head is ready) at the loop end.
    // `playhead` is the block's start on entry and where it ended on return.
    std::size_t render_loop_block(std::size_t frame_count, bool& decode_error,
                                  std::uint64_t& playhead) noexcept;
};

} // namespace liveplay::audio
