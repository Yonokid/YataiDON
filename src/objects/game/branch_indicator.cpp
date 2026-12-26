#include "branch_indicator.h"

#include <algorithm>

namespace {
    constexpr int BRANCH_ANIM_DIFF_DOWN = 41;
    constexpr int BRANCH_ANIM_DIFF_UP = 42;
    constexpr int BRANCH_ANIM_DIFF_FADE = 43;
    constexpr int BRANCH_ANIM_LEVEL_FADE = 44;
    constexpr int BRANCH_ANIM_LEVEL_SCALE = 45;

    std::unique_ptr<OutlinedText> make_caption(const char* key, float* dx, float* dy) {
        const SkinInfo* cfg = font_manager.get_text_info(key);
        const std::string label = font_manager.get_text_label(key);
        if (!cfg || label.empty()) {
            return nullptr;
        }
        *dx = cfg->x;
        *dy = cfg->y;
        return std::make_unique<OutlinedText>(label, cfg->font_size, Color::WHITE, Color::BLACK, false,
                                              cfg->outline >= 0 ? cfg->outline : 4.0f);
    }
} // namespace

BranchIndicator::BranchIndicator() {

    diff_down = tex.require_animation_copy<MoveAnimation>(BRANCH_ANIM_DIFF_DOWN);
    diff_up = tex.require_animation_copy<MoveAnimation>(BRANCH_ANIM_DIFF_UP);
    diff_fade = tex.require_animation_copy<FadeAnimation>(BRANCH_ANIM_DIFF_FADE);
    level_fade = tex.require_animation_copy<FadeAnimation>(BRANCH_ANIM_LEVEL_FADE);
    level_scale = tex.require_animation_copy<TextureResizeAnimation>(BRANCH_ANIM_LEVEL_SCALE);

    t_expert_bg = tex.get_texture("branch/expert_bg");
    t_master_bg = tex.get_texture("branch/master_bg");
    t_level_up = tex.get_texture("branch/level_up");
    t_level_down = tex.get_texture("branch/level_down");
    t_diff[static_cast<int>(BranchDifficulty::NORMAL)] = tex.get_texture("branch/normal");
    t_diff[static_cast<int>(BranchDifficulty::EXPERT)] = tex.get_texture("branch/expert");
    t_diff[static_cast<int>(BranchDifficulty::MASTER)] = tex.get_texture("branch/master");

    caption_up = make_caption("branch_level_up", &caption_dx, &caption_dy);
    caption_down = make_caption("branch_level_down", &caption_dx, &caption_dy);
}

void BranchIndicator::update(double current_ms) {
    diff_down->update(current_ms);
    diff_up->update(current_ms);
    diff_fade->update(current_ms);
    level_fade->update(current_ms);
    level_scale->update(current_ms);
}

void BranchIndicator::change_level(BranchDifficulty difficulty, Direction direction) {
    diff_2 = this->difficulty;
    this->difficulty = difficulty;

    diff_down->start();
    diff_up->start();
    diff_fade->start();
    level_fade->start();
    level_scale->start();

    this->direction = direction;
}

void BranchIndicator::draw(float y) {
    struct DirectionVisuals {
        TextureObject* texture;
        OutlinedText* caption;
        int sign;
    };

    const DirectionVisuals visuals[] = {{t_level_down, caption_down.get(), -1}, {t_level_up, caption_up.get(), 1}};

    const auto& [texture, caption, sign] = visuals[static_cast<int>(direction)];

    if (difficulty == BranchDifficulty::EXPERT) {
        tex.draw_texture(t_expert_bg,
                         {.y = y, .fade = std::clamp(1.0f - static_cast<float>(diff_fade->attribute), 0.0f, 0.5f)});
    } else if (difficulty == BranchDifficulty::MASTER) {
        tex.draw_texture(t_master_bg,
                         {.y = y, .fade = std::clamp(1.0f - static_cast<float>(diff_fade->attribute), 0.0f, 0.5f)});
    }

    tex.draw_texture(
        texture,
        {.scale = static_cast<float>(level_scale->attribute), .center = true, .y = y, .fade = level_fade->attribute});

    if (caption && t_level_up) {
        const float s = static_cast<float>(level_scale->attribute);
        const float cx = static_cast<float>(t_level_up->x[0]) + caption_dx * s;
        const float cy = y + caption_dy * s;
        caption->draw({.scale = s,
                       .x = cx - caption->width * s / 2.0f,
                       .y = cy - caption->height * s / 2.0f,
                       .fade = level_fade->attribute});
    }

    tex.draw_texture(
        t_diff[static_cast<int>(diff_2)],
        {.y = y + static_cast<float>(diff_down->attribute - diff_up->attribute) * sign, .fade = diff_fade->attribute});

    tex.draw_texture(t_diff[static_cast<int>(difficulty)],
                     {.y = y + static_cast<float>(diff_up->attribute * (sign * -1)) -
                           (tex.get_skin_config(SC::GAME_BRANCH_INDICATOR_Y_OFFSET)->y * sign * -1),
                      .fade = 1 - diff_fade->attribute});
}
