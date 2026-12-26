#pragma once

#include <memory>

#include "../../libs/gfx/text.h"
#include "../../libs/gfx/texture.h"
#include "../../libs/math/animation.h"
#include "../enums.h"

class BranchIndicator {
public:
    enum class Direction {
        DOWN,
        UP
    };

private:
    BranchDifficulty diff_2{BranchDifficulty::NORMAL};
    std::unique_ptr<MoveAnimation> diff_down;
    std::unique_ptr<MoveAnimation> diff_up;
    std::unique_ptr<FadeAnimation> diff_fade;
    std::unique_ptr<FadeAnimation> level_fade;
    std::unique_ptr<TextureResizeAnimation> level_scale;
    Direction direction{Direction::UP};
    TextureObject* t_expert_bg = nullptr;
    TextureObject* t_master_bg = nullptr;
    TextureObject* t_level_up = nullptr;
    TextureObject* t_level_down = nullptr;
    TextureObject* t_diff[3] = {}; // indexed by BranchDifficulty
    // the banners are blank art; their caption is skin text (branch_level_up / branch_level_down)
    std::unique_ptr<OutlinedText> caption_up;
    std::unique_ptr<OutlinedText> caption_down;
    float caption_dx = 0;
    float caption_dy = 0;

public:
    BranchDifficulty difficulty{BranchDifficulty::NORMAL};
    BranchIndicator();

    void update(double current_ms);
    void change_level(BranchDifficulty difficulty, Direction direction);
    void draw(float y);
};
