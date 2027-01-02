#pragma once

#include <string>

namespace sound_files {

    constexpr float STREAM_SECONDS = 1.0f;

    // The mixer's rate: every file is presented at this rate, so the engine never resamples.
    void set_mixer_rate(int rate);
    // Only there a read never blocks.
    void this_is_the_mixer_thread();

    // Called when the audio device closes: the game is about to reload its skin and needs the heap in one piece.
    void release_kept();
    // Only the latest request is kept.
    void prepare(std::string path);
    void probe(const std::string& path) noexcept;
    bool prepared(const std::string& path);

} // namespace sound_files
