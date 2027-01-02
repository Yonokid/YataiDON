#pragma once

#include <string_view>

namespace overlay {

    // Call once, after gfxInitDefault.
    void init();
    void log_line(std::string_view line);
    void frame_end();
    void frame_started();
    void still_here();
    double frame_elapsed_ms();
    void bottom_changed(bool drum);
    bool watched();
    void toggle_bottom();

} // namespace overlay
