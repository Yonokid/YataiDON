#pragma once

#include <memory>

#include "../../libs/gfx/texture.h"
#include "../../libs/math/animation.h"
#include "../enums.h"

class Judgment {
private:
    Judgments type;

    std::unique_ptr<FadeAnimation> fade_animation_1;
    std::unique_ptr<FadeAnimation> fade_animation_2;
    std::unique_ptr<FadeAnimation> fade_animation_3; // null when the skin has no animation 77
    std::unique_ptr<MoveAnimation> move_animation;
    std::unique_ptr<TextureChangeAnimation> texture_animation;
    TextureObject* t_effect = nullptr;
    TextureObject* t_outer_effect = nullptr;
    TextureObject* t_text = nullptr;
    bool big_outer = false;
    std::unique_ptr<TextureResizeAnimation> outer_scale;
    TextureObject* t_ray = nullptr;
    std::unique_ptr<TextureResizeAnimation> ray_scale;
    std::unique_ptr<FadeAnimation> ray_fade;
    std::unique_ptr<TextureResizeAnimation> ray2_scale;
    std::unique_ptr<FadeAnimation> ray2_fade;

public:
    Judgment(Judgments type, bool big);

    void update(double current_ms);

    void draw_effect(float judge_x, float judge_y);

    void draw_ray_effect(float judge_x, float judge_y);

    void draw_outer_effect(float judge_x, float judge_y);

    bool uses_additive() const { return t_outer_effect != nullptr; }

    void draw_text(float judge_x, float judge_y);

    bool is_finished() const;
};
