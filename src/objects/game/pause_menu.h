#pragma once

#include <vector>

#include "../../libs/file/script.h"
#include "../../libs/screen.h"

class PauseMenu : public LuaScript {
public:
    enum class Action {
        NONE,
        RESUME,
        RESTART,
        QUIT,
        SWITCH_MODE
    };

    struct Mode {
        Screens screen;
        const char* label_key;
        bool enabled;
    };

    bool open = false;
    bool show_note = true;
    int index = 0;
    Screens chosen_mode = Screens::GAME;

    void init_textures();
    void unload();

    void open_menu(double now_ms, std::vector<Mode> available_modes);
    void close();
    void step(bool down);
    Action confirm();
    bool back();

    void draw(double now_ms);

private:
    int row_count() const;
    bool has_enabled_mode() const;
    std::vector<Mode> modes;
    bool in_modes = false;
    double opened_ms = 0.0;
    sol::protected_function fn_draw;
};
