#include "pause_menu.h"

#include <algorithm>

void PauseMenu::init_textures() {
    fn_draw = {};
    if (!load("PauseMenu", "pause_menu")) {
        return;
    }
    fn_draw = lua_object["draw"];
}

void PauseMenu::unload() {
    fn_draw = {};
    lua_object = sol::table();
}

void PauseMenu::open_menu(double now_ms, std::vector<Mode> available_modes) {
    open = true;
    index = 0;
    in_modes = false;
    modes = std::move(available_modes);
    opened_ms = now_ms;
}

void PauseMenu::close() {
    open = false;
}

int PauseMenu::row_count() const {
    if (in_modes) {
        return static_cast<int>(modes.size()) + 1; // + the back row
    }
    return has_enabled_mode() ? 4 : 3;
}

bool PauseMenu::has_enabled_mode() const {
    return std::ranges::any_of(modes, [](const Mode& m) { return m.enabled; });
}

void PauseMenu::step(bool down) {
    const int count = row_count();
    index = ((index + (down ? 1 : -1)) % count + count) % count;
}

PauseMenu::Action PauseMenu::confirm() {
    if (in_modes) {
        if (index == static_cast<int>(modes.size())) {
            back();
            return Action::NONE;
        }
        if (!modes[index].enabled) {
            return Action::NONE;
        }
        chosen_mode = modes[index].screen;
        return Action::SWITCH_MODE;
    }
    switch (index) {
    case 0:
        return Action::RESUME;
    case 1:
        return Action::RESTART;
    case 2:
        if (has_enabled_mode()) {
            in_modes = true;
            index = 0;
            return Action::NONE;
        }
        return Action::QUIT;
    default:
        return Action::QUIT;
    }
}

// leaves the mode list; false when already on the main rows
bool PauseMenu::back() {
    if (!in_modes) {
        return false;
    }
    in_modes = false;
    index = 2;
    return true;
}

void PauseMenu::draw(double now_ms) {
    if (!open) {
        return;
    }
    std::vector<std::string> keys;
    std::vector<int> enabled;
    for (const Mode& m : modes) {
        keys.emplace_back(m.label_key);
        enabled.push_back(m.enabled);
    }
    call(fn_draw, "PauseMenu:draw", index, now_ms - opened_ms, in_modes, has_enabled_mode(), sol::as_table(keys),
         sol::as_table(enabled), show_note);
}
