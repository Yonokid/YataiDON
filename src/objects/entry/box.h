#pragma once

#include "../../libs/file/script.h"
#include "../../libs/screen.h"

class Box : public LuaScript {
private:
    float x;
    float y;
    float static_x;
    float left_x;
    float static_left;
    float right_x;
    float static_right;
    float y_pos;
    float static_y;
    MoveAnimation* open;
    bool is_selected;
    bool moving_left;
    bool moving_right;
    bool moving_up;
    bool moving_down;

    sol::protected_function fn_draw;
    sol::protected_function fn_contains;

public:
    float width;
    float scroll_x = 0;
    Screens location;
    MoveAnimation* move;
    Box(const std::string& text_str, int font_size, Screens location, const std::string& mode_key_override = "");
    void set_positions(float x, float y = 0);
    void update(double current_ms, bool is_selected);
    void move_left();
    void move_right();
    void move_up();
    void move_down();
    void draw(float fade, bool has_prev = false, bool has_next = false, bool disabled = false);
    // Touch hit test on the board as drawn: the skin's EntryBox:contains when it has one, else the closed box,
    // or the opened highlight while selected.
    bool contains(Vec2 world, bool vertical);
};
