#pragma once

#include <cmath>
#include <cstdint>

#include "../../../libs/gfx/color_utils.h"
#include "../../../libs/gfx/text.h"
#include "../../enums.h"
#include "gradient_textures.h"

struct BoxDef {
    std::string name;
    int texture_index = TEXTURE_FLAT;
    GenreIndex genre_index;
    std::string genre_label;
    std::string collection;
    bool collab = false;
    std::vector<Color> back_color;
    std::optional<Color> fore_color;
    std::vector<Color> box_color;
    std::array<std::string, 3> explanation;
};

inline size_t utf8_char_count(const std::string& s) {
    size_t count = 0;
    for (unsigned char c : strip_text_markup(s)) {
        if ((c & 0xC0) != 0x80) {
            ++count;
        }
    }
    return count;
}

class BaseBox {
public:
    // Changes whenever a closed box's picture does, apart from its place and fade; never the number of another box.
    uint32_t picture_number() {
        if (const uint64_t now = look(); now != numbered_look) {
            numbered_look = now;
            number = next_number++;
        }
        return number;
    }

    bool text_loaded = false;
    GenreIndex genre_index;
    std::string genre_label;
    std::string text_name;
    int texture_index = TEXTURE_FLAT;
    std::string collection;
    bool collab = false;
    std::array<std::string, 3> explanation;

    std::vector<Color> back_color;
    GradientTextures gradients;
    Color fore_color;
    Color text_color = Color::WHITE;

    std::unique_ptr<FadeAnimation> fade;
    std::unique_ptr<MoveAnimation> open_anim;
    std::unique_ptr<FadeAnimation> open_fade;

    float position;
    float cross_pos = 0.0f;
    float cross_target = 0.0f;
    float cross_lead = 0.0f; // cross_pos - cross_target at glide start
    float move_delta = 0.0f; // row-axis span of the active move (0 = none)
    void snap_cross(float x) {
        cross_pos = cross_target = x;
        cross_lead = 0.0f;
    }
    void glide_cross(float x) {
        cross_lead = cross_pos - x;
        cross_target = x;
    }
    bool vertical = false;
    float left_bound = 0.0f;
    float right_bound = 0.0f;

    float ride = 0.0f;
    float box_x() const { return vertical ? cross_pos : position + ride; }
    float box_y() const { return vertical ? position : 0.0f; }

    fs::path path;

    bool is_new = false;
    bool preserve_order = false;
    int sort_rank = 0;

    BaseBox(fs::path path, const BoxDef& box_def);
    virtual ~BaseBox();

    virtual void preregister_text();
    virtual void load_text();
    // Drops the labels and images load_text() built; the next on-screen frame rebuilds them.
    virtual void unload_text();

    virtual void draw_score_history() {}

    virtual void reset();

    void set_position(float target_position);
    void skip_move();
    void move_unseen(float target_position, float duration);
    float move_target() const { return target_position; }
    virtual void expand_box();
    virtual void close_box();

    virtual void enter_box();
    virtual void exit_box();

    void fade_in(float delay, float duration = 266);
    void fade_out(float duration = 166);

    void move_box(float target_position, float duration, float delay = 0.0f,
                  std::optional<EaseType> ease = EaseType::Cubic);
    virtual void update(double current_time);

    const char* draw_state() const {
        if (yellow_box_active && is_diff_select) {
            return "diff_select";
        }
        if (yellow_box_active && yellow_box_opened) {
            return "open";
        }
        return "closed";
    }
    virtual const char* lua_kind() const { return "box"; }
    // The base/folder boards recolour their green folder texture through a shader when a
    // genre carries a custom box/back colour. Lua skins cannot express a shader, so the
    // recolor is exposed as begin/end guards wrapping the same draw_texture calls the skin
    // already makes (see draw_closed() / draw_open_bg()).
    bool has_recolor() const { return shader_loaded && texture_index == TEXTURE_FLAT && !gradients.active(); }
    bool has_flat_recolor() const { return shader_loaded && texture_index == TEXTURE_FLAT; }
    bool has_gradient() const { return gradients.active(); }
    std::shared_ptr<TextureObject> gradient_texture(const std::string& name) { return gradients.get(name); }
    void begin_recolor() {
        if (shader_loaded) {
            begin_shader_mode(shader);
        }
    }
    void end_recolor() {
        if (shader_loaded) {
            end_shader_mode();
        }
    }

    OutlinedText* horizontal_name() {
        if (!horizontal_name_cache) {
            float font_size = tex.get_skin_config(SC::SONG_SELECT_BOX_NAME)->font_size;
            if (utf8_char_count(text_name) >= 30) {
                font_size -= static_cast<int>(10 * tex.screen_scale);
            }
            horizontal_name_cache = std::make_unique<OutlinedText>(text_name, font_size, text_color, fore_color, false);
        }
        return horizontal_name_cache.get();
    }

private:
    static inline uint32_t next_number = 1; // main thread only
    uint32_t number = 0;
    uint64_t numbered_look = ~uint64_t{0};

protected:
    // A hash of everything in a closed box's picture that may change while it is on screen, except labels.
    virtual uint64_t look() const { return shader_loaded; }

    std::unique_ptr<MoveAnimation> move;

    Shader shader;
    std::shared_ptr<Shader> shader_owner;
    bool shader_loaded = false;

    std::unique_ptr<OutlinedText> horizontal_name_cache;

    // Box state: whether the box is expanded/opened and in diff-select. The yellow-box
    // geometry and animation driving now live in Lua; the engine only tracks the state and
    // derives the box bounds from the (Lua-advanced) animation attributes.
    bool yellow_box_active = false;
    bool yellow_box_opened = false;
    bool is_diff_select = false;
    float yellow_right_width = 0.0f;        // yellow_box_right texture width (non-diff right bound)
    float folder_texture_left_width = 0.0f; // closed-box left/right bounds
    float folder_texture_right_width = 0.0f;

    float target_position;
    float unseen_duration = 0.0f;
    bool resting = false;
    double bar_open_started_at = 0.0;
};
