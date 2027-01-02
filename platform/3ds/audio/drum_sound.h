#pragma once

#include <atomic>
#include <span>

// Don and ka go straight to the console's second sound chip, CSND, past the frame, the mixer and the DSP. Without CSND
// the drum has DSP channels of its own.
namespace drum_sound {

    constexpr int VOICES = 4;

    void open(float rate, const std::atomic<bool>& suspended);
    void close();

    void set(int voice, std::span<const float> stereo);
    bool has_sound(int voice);
    // Any thread. A voice asked for again starts over, as in the mixer. False: nothing was started.
    bool play(int voice);

    bool on_chip();

} // namespace drum_sound
