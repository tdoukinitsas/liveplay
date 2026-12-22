// ============================================================================
// liveplay/audio/device_open.hpp
// ----------------------------------------------------------------------------
// How wide a playback device is opened, and what may happen between LivePlay's
// lanes and the hardware's channels. The answer to the second is: nothing.
//
// Outputs are addressed by hardware channel, so lane N has to come out of
// channel N and nowhere else. This used to ask miniaudio for two channels
// whatever the device was. miniaudio then converted that stereo pair to the
// device's real width by speaker position, so on a 16-channel interface
// channel 1 was also heard, quieter, on 3, 5 and 7, and channels 3 and up
// could not be reached at all (issue #107).
//
// A device is therefore opened at its own width, where the conversion is a
// straight copy. Spreading a signal over more speakers is a mixing decision;
// if LivePlay ever offers it, it belongs in the mixer, under the operator's
// control.
// ============================================================================
#pragma once

#include <miniaudio.h>

namespace liveplay::audio {

// Initialise `dev` for playback from `cfg`, at the device's own channel count.
// `cfg.playback.channels` is ignored; read `dev->playback.channels` afterwards
// for the number of interleaved lanes the data callback has to fill.
inline ma_result init_playback_device(ma_context* ctx, ma_device_config cfg,
                                      ma_device* dev) {
    cfg.playback.channels = 0;   // 0 = whatever the device has
    // The default device can be swapped underneath a running stream, and the
    // lane count is fixed by then. In this mode lanes the new device also has
    // carry on and the rest go quiet; the default mode would spread them.
    cfg.playback.channelMixMode = ma_channel_mix_mode_simple;

    const ma_result result = ma_device_init(ctx, &cfg, dev);
    if (result != MA_SUCCESS || dev->playback.internalChannels >= 2) return result;

    // A one-channel device still gets two lanes, folded together: a stereo
    // output pointed at it must not lose its right-hand side.
    //
    // The fold needs the channel to be labelled mono. One labelled as a
    // speaker position (centre, say) is only reached by the positional mode.
    if (dev->playback.internalChannelMap[0] != MA_CHANNEL_MONO) {
        cfg.playback.channelMixMode = ma_channel_mix_mode_rectangular;
    }
    ma_device_uninit(dev);
    cfg.playback.channels = 2;
    return ma_device_init(ctx, &cfg, dev);
}

} // namespace liveplay::audio
