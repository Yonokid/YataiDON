#pragma once

#include <array>
#include <cstdint>

// The button register shows a press at once; the HID service reads it every 4 ms and is what the game plays by. The
// register starts the sound, and the service's news of the same press then finds it started.
class DrumButtons {
public:
    static constexpr int8_t NO_VOICE = -1;
    using Voices = std::array<int8_t, 32>;

    static constexpr Voices silent() {
        Voices voices{};
        voices.fill(NO_VOICE);
        return voices;
    }

    // `settle`: a contact must have been open this long before it can be pressed again (contacts bounce).
    // `news_within`: how long after the register the service may take to tell of the same press.
    DrumButtons(uint64_t settle, uint64_t news_within) : settle_(settle), news_within_(news_within) {}

    uint32_t held = 0;
    uint32_t pressed = 0;
    Voices sounded = silent();

    // The HID service leaves out one of two opposite directions; so does this.
    static constexpr uint32_t without_opposites(uint32_t down) {
        return down & ~(2 * (down & 0x40) | ((down & 0x20) >> 1));
    }

    template<class Play>
    void register_shows(uint32_t down, uint64_t now, const Voices& voices, Play&& play) {
        for (uint32_t left = down | closed_; left != 0; left &= left - 1) {
            const int bit = __builtin_ctz(left);
            const uint32_t mask = 1u << bit;
            if ((down & mask) == 0) {
                if (now - last_closed_[bit] >= settle_) {
                    closed_ &= ~mask;
                }
                continue;
            }
            last_closed_[bit] = now;
            if ((closed_ & mask) != 0) {
                continue;
            }
            closed_ |= mask;
            // Still held for the service: the game will get no press from this unless the service sees the release too,
            // and then it tells of the press itself.
            if ((held & mask) == 0 && voices[bit] != NO_VOICE && play(voices[bit])) {
                waiting_[bit] = voices[bit];
                waiting_since_[bit] = now;
            }
        }
    }

    template<class Play>
    void service_shows(uint32_t down, uint64_t now, const Voices& voices, Play&& play) {
        const uint32_t fresh = down & ~held;
        held = down;
        pressed |= fresh;
        for (uint32_t left = fresh; left != 0; left &= left - 1) {
            const int bit = __builtin_ctz(left);
            if (waiting_[bit] != NO_VOICE && now - waiting_since_[bit] <= news_within_) {
                sounded[bit] = waiting_[bit];
            } else {
                sounded[bit] = voices[bit] != NO_VOICE && play(voices[bit]) ? voices[bit] : NO_VOICE;
                closed_ |= 1u << bit; // the register must not start it again
                last_closed_[bit] = now;
            }
            waiting_[bit] = NO_VOICE;
        }
    }

private:
    uint64_t settle_, news_within_;
    uint32_t closed_ = 0;
    std::array<uint64_t, 32> last_closed_{}, waiting_since_{};
    Voices waiting_ = silent(); // started by the register, not yet told of by the service
};
