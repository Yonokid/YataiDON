#pragma once

#include <atomic>
#include <string>

#include "../../../src/platform/platform.h"

namespace audio_ndsp {

    // `frames` comes back as the size of one buffer. Without DSP firmware the mixer still runs at its real pace and its
    // output is dropped.
    PlatformAudioDevice* open(PlatformMixCallback mix, void* context, double& sample_rate, unsigned long& frames,
                              const std::atomic<bool>& suspended);
    void close(PlatformAudioDevice* device);

    void tell_player(const std::string& screen);

    double song_lag_ms();

} // namespace audio_ndsp
