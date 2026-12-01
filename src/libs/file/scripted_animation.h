#pragma once

#include <format>
#include <string>
#include <utility>

#include "script.h"

class ScriptedAnimation : public LuaScript {
    sol::protected_function fn_update;
    sol::protected_function fn_draw;
    std::string update_context;
    std::string draw_context;

public:
    template<typename... Args>
    ScriptedAnimation(const std::string& class_name, const std::string& script_name, Args&&... args)
        : update_context(std::format("{}:update", class_name)), draw_context(std::format("{}:draw", class_name)) {
        if (!load(class_name, script_name, std::forward<Args>(args)...)) {
            return;
        }
        fn_update = lua_object["update"];
        fn_draw = lua_object["draw"];
    }

    void update(double current_ms) { call(fn_update, update_context, current_ms); }
    void draw() { call(fn_draw, draw_context); }
};
