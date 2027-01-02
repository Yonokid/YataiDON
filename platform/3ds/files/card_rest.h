#pragma once

// When the card may be written to: every read waits behind a write, which takes 60 ms to 2.5 s.
namespace card_rest {

    void frame(bool buttons);
    // No song, no screen that loads, and no button for two seconds: time for a short write. Any thread.
    bool now();
    // The same for longer in song select: for files that can wait.
    bool for_long();
    // The player is moving through song select (a button was down within the last 0.7 s), or a screen loads or came up
    // within the last two seconds. Any thread.
    bool browsing_or_loading();

} // namespace card_rest
