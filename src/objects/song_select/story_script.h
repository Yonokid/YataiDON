#pragma once

#include "../../libs/file/script.h"

class StoryScript : public LuaScript {
    sol::protected_function fn_update;
    sol::protected_function fn_input;
    sol::protected_function fn_draw;
    sol::protected_function fn_is_done;
    sol::protected_function fn_played;

    void bind();
    double idle_step_ms = -1.0; // last page turn made by advance_when_idle()

public:
    enum Action {
        LEFT = 1,
        RIGHT = 2,
        DECIDE = 3
    };

    template<typename... Args>
    StoryScript(const std::string& class_name, const std::string& script_name, Args&&... args) {
        if (load(class_name, script_name, std::forward<Args>(args)...)) {
            bind();
        }
    }
    bool unavailable() const { return !fn_input.valid(); }
    void update(double current_ms);
    void input(Action action);
    // Arcade (countdowns running): with no input for IDLE_STEP_MS, turn one page as a player would, so an
    // unattended cabinet is not held on the intro. The time matches the 20 s the skins give a story line.
    static constexpr double IDLE_STEP_MS = 20000.0;
    void advance_when_idle(double current_ms);
    void draw();
    bool is_done();
    std::vector<std::string> played();
};
