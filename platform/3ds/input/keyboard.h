#pragma once

namespace keyboard {
    // Takes both screens and the GPU: only between two frames, right after aptMainLoop.
    void show_if_asked();

    void press_space();

    // None while input is locked.
    void press_ctrl(bool right);

    void poll();

    bool take_shown();

    bool take_replacement();
} // namespace keyboard
