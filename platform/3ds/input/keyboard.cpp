// The system's keyboard applet for the game's text fields. This port has no SDL video driver to answer for an on-screen
// keyboard, so the SDL calls end here (--wrap).
#include "keyboard.h"

#include <3ds.h>
#include <SDL3/SDL.h>
#include <array>
#include <cstdio>
#include <string>

#include "../../../src/libs/math/animation.h"

namespace {
    constexpr int LONGEST = 255;
    constexpr int RELEASED_FRAMES = 2;
    constexpr int OPENED_FRAMES = 3;
    bool asked = false;
    bool answered = false, accepted = false;
    bool replacement = false;
    bool shown = false;
    int released = 0, opened = 0;
    std::string typed;

    void send_key(SDL_Scancode scancode, SDL_Keycode key) {
        SDL_Event event{};
        event.type = SDL_EVENT_KEY_DOWN;
        event.key.scancode = scancode;
        event.key.key = key;
        event.key.down = true;
        SDL_PushEvent(&event);
        event.type = SDL_EVENT_KEY_UP;
        event.key.down = false;
        SDL_PushEvent(&event);
    }

    bool show(const char* initial, std::string& text) {
        static SwkbdState state;
        static std::array<char, LONGEST * 3 + 1> buffer; // a UTF-16 unit is at most three bytes of UTF-8
        buffer.fill('\0');
        swkbdInit(&state, SWKBD_TYPE_NORMAL, 2, LONGEST);
        swkbdSetValidation(&state, SWKBD_ANYTHING, 0, 0);
        swkbdSetFeatures(&state,
                         SWKBD_DARKEN_TOP_SCREEN | SWKBD_PREDICTIVE_INPUT | SWKBD_ALLOW_HOME | SWKBD_ALLOW_POWER);
        swkbdSetInitialText(&state, initial);
        const SwkbdButton button = swkbdInputText(&state, buffer.data(), buffer.size());
        std::printf("keyboard: closed with button %d, result %d\n", static_cast<int>(button),
                    static_cast<int>(swkbdGetResult(&state)));
        text = buffer.data();
        return button == SWKBD_BUTTON_CONFIRM;
    }
} // namespace

void keyboard::show_if_asked() {
    if (!asked) {
        opened = 0;
        return;
    }
    // The song search opens a window for its text, which locks all input until it is there. The game's clock stands
    // still while the keyboard is shown: opened at once, it froze the window half open, and its answer closed the
    // window before the lock was given back, which left the game without input for good.
    opened = is_input_locked() ? 0 : opened + 1;
    if (opened < OPENED_FRAMES) {
        return;
    }
    asked = false;
    const char* initial = SDL_GetHint("YATAIDON_TEXT_INPUT_INITIAL");
    typed.clear();
    accepted = show(initial ? initial : "", typed);
    answered = shown = true;
    released = 0;
}

void keyboard::press_space() {
    send_key(SDL_SCANCODE_SPACE, SDLK_SPACE);
}

void keyboard::press_ctrl(bool right) {
    if (!is_input_locked()) { // the game looks at the lock for buttons, not for these keys
        send_key(right ? SDL_SCANCODE_RCTRL : SDL_SCANCODE_LCTRL, right ? SDLK_RCTRL : SDLK_LCTRL);
    }
}

void keyboard::poll() {
    if (!answered) {
        return;
    }
    // The press that closed the keyboard must not reach the game as well: wait until nothing is held.
    released = hidKeysHeld() == 0 ? released + 1 : 0;
    if (released < RELEASED_FRAMES) {
        return;
    }
    answered = false;
    if (!accepted) {
        send_key(SDL_SCANCODE_ESCAPE, SDLK_ESCAPE);
        return;
    }
    replacement = true;
    if (!typed.empty()) {
        SDL_Event event{};
        event.type = SDL_EVENT_TEXT_INPUT;
        event.text.text = typed.c_str(); // read by the game's event watch before SDL_PushEvent returns
        SDL_PushEvent(&event);
    }
    send_key(SDL_SCANCODE_RETURN, SDLK_RETURN);
}

bool keyboard::take_shown() {
    const bool value = shown;
    shown = false;
    return value;
}

bool keyboard::take_replacement() {
    const bool value = replacement;
    replacement = false;
    return value;
}

// main_window() is a stand-in without an SDL window behind it, so none of these may reach SDL.
extern "C" {
bool __wrap_SDL_HasScreenKeyboardSupport() {
    return true;
}

bool __wrap_SDL_ScreenKeyboardShown(SDL_Window*) {
    return false; // the game stands still while it is shown
}

bool __wrap_SDL_StartTextInput(SDL_Window*) {
    asked = true;
    return true;
}

bool __wrap_SDL_StopTextInput(SDL_Window*) {
    asked = answered = replacement = false;
    return true;
}

bool __wrap_SDL_GetWindowSize(SDL_Window*, int* width, int* height) {
    *width = *height = 0;
    return false;
}

bool __wrap_SDL_GetWindowSizeInPixels(SDL_Window*, int* width, int* height) {
    *width = *height = 0;
    return false;
}
}
