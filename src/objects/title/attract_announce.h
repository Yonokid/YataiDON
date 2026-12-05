#pragma once

#include <string>
#include <vector>

#include "../../libs/file/script.h"

// Attract-mode campaign badge, or the tournament kit icon (Scripts/title/attract_announce.lua)
class AttractAnnounce : public LuaScript {
    sol::protected_function fn_update;
    sol::protected_function fn_draw;

public:
    AttractAnnounce() = default;
    AttractAnnounce(const std::string& mode, const std::vector<std::string>& campaigns);
    void update(double current_ms);
    void draw(float fade = 1.0f);
};
