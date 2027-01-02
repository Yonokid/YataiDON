#pragma once

namespace lua_pacing {

    // A frame's work is done and handed to the GPU; `elapsed_ms` of the refresh are used up. `behind`: the next frame
    // starts right away instead of waiting for the screen, so the time spent here is taken from it.
    void frame_end(double elapsed_ms, bool behind = false);
    void frame_dropped();
    // `now`: a whole collection inside this frame, a hitch rather than running out.
    void memory_low(bool now);

} // namespace lua_pacing
