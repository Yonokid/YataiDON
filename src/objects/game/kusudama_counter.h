#pragma once

#include <array>
#include <optional>

#include "../../libs/file/script.h"

// Counting, animations and drawing live in game/kusudama_counter.lua.
class KusudamaCounter : public LuaScript {
private:
    bool fx = false;
    sol::protected_function fn_update, fn_miss, fn_draw, fn_popped, fn_missed, fn_finished, fn_draw_back, fn_chara_pos;

public:
    KusudamaCounter(int total);

    void update(double current_ms, int count);
    void draw_back(); // under the characters that stand beside the ball
    void draw();
    // {x, y, scale} of a player's character while it plays beside the ball; empty leaves it in its lane
    std::optional<std::array<float, 3>> chara_pos(bool is_2p);
    bool is_finished();
    bool has_popped();

    // Skins with the effect layers keep the counter on screen while the ball falls after a failed kusudama.
    bool can_miss() const { return fx; }
    bool has_missed();
    void miss(double current_ms);
};
