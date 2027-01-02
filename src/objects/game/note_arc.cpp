#include "note_arc.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <tuple>

NoteArc::NoteArc(NoteType note_type, double current_ms, PlayerNum player_num, bool big, bool is_balloon, float start_x,
                 float start_y, bool rainbow_arc, bool synchro, bool fade, const std::string& rare_key)
    : is_balloon(is_balloon), start_ms(current_ms), note_type(note_type), is_big(big) {
    NoteType texture_note_type = note_type;
    if (big) {
        if (note_type == NoteType::DON) {
            texture_note_type = NoteType::DON_L;
        } else if (note_type == NoteType::KAT) {
            texture_note_type = NoteType::KAT_L;
        }
    }
    if (note_type == NoteType::BALLOON_HEAD || is_balloon) {
        texture_note_type = NoteType::DON_L;
    }

    if (!script_manager.has_lua_script("note_arc")) {
        flight.emplace(texture_note_type, big, is_balloon, player_num == PlayerNum::P2, start_x, start_y, rainbow_arc,
                       synchro, fade, rare_key);
        firework_frames = flight->firework_frames;
    } else if (load("NoteArc", "note_arc", static_cast<int>(texture_note_type), big, is_balloon,
                    static_cast<int>(player_num), start_x, start_y, rainbow_arc, synchro, fade, rare_key)) {
        fn_draw = lua_object["draw"];
        firework_frames = lua_object["firework_frames"].get_or(0);
    }
}

void NoteArc::update(double current_ms) {
    // elapsed_ms keeps running past the arc so trailing fireworks can finish
    elapsed_ms = std::max(0.0, current_ms - start_ms);
    current_progress = std::min(1.0, elapsed_ms / (arc_duration * 16.67));
}

void NoteArc::draw(float y) {
    if (flight) {
        flight->draw(y, elapsed_ms, arc_duration * 16.67);
        return;
    }
    call(fn_draw, "NoteArc:draw", y, elapsed_ms, arc_duration * 16.67);
}

bool NoteArc::is_finished() const {
    double end_ms = arc_duration * 16.67;
    if (is_balloon) {
        end_ms *= 1.5;
    }
    end_ms += firework_frames * 16.67;
    return elapsed_ms >= end_ms;
}

bool NoteArc::is_note_finished() const {
    return current_progress >= 1.0;
}

bool NoteArc::consume_note_finished() {
    if (note_finished_handled || !is_note_finished()) {
        return false;
    }
    note_finished_handled = true;
    return true;
}

namespace {
    constexpr double FRAME_MS = 16.67;
    constexpr double START_X = 350;
    constexpr double BALLOON_P2_Y = 435;
    constexpr int SPARKS = 6;
    constexpr double CROUCH_FRAMES = 9, FLIGHT_FRAMES = 26;
    constexpr double ARM_TILT = 45;
} // namespace

NoteArc::Flight::Flight(NoteType texture, bool big, bool balloon, bool p2, double start_x, double start_y,
                        bool rainbow_arc, bool synchro, bool fade, const std::string& rare_key)
    : speed(31.0 / 30.0), rainbow_x(0.0), rainbow_y(p2 ? BALLOON_P2_Y * tex.screen_scale : 0.0), p2(p2), big(big),
      balloon(balloon), rainbow_arc(rainbow_arc), fade(fade) {
    const double scale = tex.screen_scale;
    const SkinInfo& target = *tex.get_skin_config(SC::GAME_GAUGE_HIT_EFFECT_NOTE);
    sx = start_x + START_X * scale;
    sy = start_y + tex.get_skin_config(SC::GAME_NOTES)->y;
    ex = target.x;
    ey = target.y + (p2 ? target.height : 0.0);
    c1x = sx + (p2 ? 120 : 134) * scale;
    c1y = sy + (p2 ? 325 : -316) * scale;
    c2x = ex + (p2 ? -211 : -201) * scale;
    c2y = ey + (p2 ? 278 : -281) * scale;

    const auto plain = find_skin_texture("game/notes/" + std::to_string(static_cast<int>(texture)));
    note = rare_key.empty() ? nullptr : find_skin_texture("waiwai_game/" + rare_key);
    if (!note) {
        note = plain;
    }
    note_width = plain ? plain->width : 0.0;
    rainbow = find_skin_texture(rainbow_arc ? "game/balloon/rainbow_angled" : "game/balloon/rainbow");
    if (big || rainbow_arc) {
        firework = find_skin_texture("game/hit_effect/firework");
    }
    if (firework) {
        firework_frames =
            std::max(firework->frame_count(), firework->crop_data ? static_cast<int>(firework->crop_data->size()) : 0);
    }
    if (!rainbow_arc) {
        return;
    }
    const double down = p2 ? -1.0 : 1.0;
    const double cx = sx + 323 * scale, cy = sy - 364 * down * scale;
    ex = sx + 812 * scale;
    ey = sy - 348 * down * scale;
    c1x = sx + (cx - sx) * 2 / 3;
    c1y = sy + (cy - sy) * 2 / 3;
    c2x = ex + (cx - ex) * 2 / 3;
    c2y = ey + (cy - ey) * 2 / 3;
    speed = 1.0;
    rainbow_x = sx + note_width / 2 - 119 * scale;
    rainbow_y = sy + note_width / 2 - (p2 ? 77 : 433) * scale;
    if (synchro) {
        arm = find_skin_texture("waiwai_game/effect/synchro_arm_flight");
    }
}

std::pair<double, double> NoteArc::Flight::point(double progress) const {
    const double t = std::min(progress * speed, 1.0);
    const double u = 1.0 - t;
    const double b0 = u * u * u, b1 = 3.0 * u * u * t, b2 = 3.0 * u * t * t, b3 = t * t * t;
    return {std::trunc(b0 * sx + b1 * c1x + b2 * c2x + b3 * ex), std::trunc(b0 * sy + b1 * c1y + b2 * c2y + b3 * ey)};
}

void NoteArc::Flight::draw_rainbow(double y, double raw_progress) const {
    const double trail_start = std::max(0.0, raw_progress - 0.5);
    const double trail_end = std::min(raw_progress, 1.0);
    if (trail_end <= trail_start) {
        return;
    }
    const double rainbow_width = rainbow->width, rainbow_height = rainbow->height;
    const double crop_start = std::floor(trail_start * rainbow_width + 0.5);
    const double crop_width = std::floor(trail_end * rainbow_width + 0.5) - crop_start;
    if (crop_width <= 0.0) {
        return;
    }
    tex.draw_texture(rainbow.get(), {.x = static_cast<float>(rainbow_x + crop_start),
                                     .y = static_cast<float>(y + rainbow_y),
                                     .x2 = static_cast<float>(-rainbow_width + crop_width),
                                     .src = Rect{static_cast<float>(crop_start), 0.0f, static_cast<float>(crop_width),
                                                 static_cast<float>(p2 ? -rainbow_height : rainbow_height)}});
}

void NoteArc::Flight::draw_fireworks(double y, double elapsed_ms, double duration_ms) const {
    const double half = note_width * 0.6 / 2.0;
    for (int i = 0; i <= 8; i++) {
        const double spawn_ms = (3 + 3 * i) * FRAME_MS;
        const double age_ms = elapsed_ms - spawn_ms;
        const double frame = std::floor(age_ms / FRAME_MS);
        if (age_ms >= 0.0 && frame < firework_frames) {
            const auto [fx, fy] = point(std::min(spawn_ms / duration_ms, 1.0));
            tex.draw_texture(firework.get(), {.frame = static_cast<int>(frame),
                                              .scale = 0.8f,
                                              .x = static_cast<float>(fx - half),
                                              .y = static_cast<float>(y + fy - half)});
        }
    }
}

void NoteArc::Flight::draw_rainbow_sparks(double y, double elapsed_ms, double duration_ms) const {
    if (!firework) {
        return;
    }
    const double half_note = note_width / 2.0, half = firework->width / 2.0;
    const double delay_ms = (arm ? 6 : 0) * FRAME_MS;
    for (int i = 0; i < SPARKS; i++) {
        const double spawn_ms = (6 + 3 * i) * FRAME_MS;
        const double age_ms = elapsed_ms - spawn_ms - delay_ms;
        const double frame = std::floor(age_ms / FRAME_MS);
        if (age_ms >= 0.0 && frame < firework_frames) {
            const auto [fx, fy] = point((spawn_ms - 3.5 * FRAME_MS) / duration_ms);
            tex.draw_texture(firework.get(), {.frame = static_cast<int>(frame),
                                              .x = static_cast<float>(fx + half_note - half),
                                              .y = static_cast<float>(y + fy + half_note - half)});
        }
    }
}

// Crouches for CROUCH_FRAMES, then flies with both partners' arms, tilting as it goes.
void NoteArc::Flight::draw_synchro(double y, double elapsed_ms) const {
    const double frames = elapsed_ms / FRAME_MS;
    const double flown = (frames - CROUCH_FRAMES) / FLIGHT_FRAMES;
    if (flown >= 1.0) {
        return;
    }
    const double scale = tex.screen_scale;
    const double down = p2 ? -1.0 : 1.0;
    double crouch = 0.0, tilt = 0.0;
    double x = sx, note_y = sy;
    if (flown < 0.0) {
        const double left = 1.0 - std::min(frames / 4.0, 1.0);
        crouch = frames < 4.0 ? 1.0 - left * left : (CROUCH_FRAMES - frames) / 5.0;
    } else {
        tilt = flown;
        std::tie(x, note_y) = point(1.0 - (1.0 - flown) * (1.0 - flown));
    }

    const double half = note_width / 2.0;
    const double angle = ARM_TILT * tilt * std::numbers::pi / 180.0;
    const double mid_x = x + half - 23 * scale * tilt;
    const double mid_y = y + note_y + half + down * (54 - 15 * tilt) * scale;
    for (const double arm_x : {-17.0, 21.0}) {
        tex.draw_texture(arm.get(), {.mirror = p2 ? Mirror::VERTICAL : Mirror::NONE,
                                     .x = static_cast<float>(mid_x + arm_x * std::cos(angle) * scale),
                                     .y = static_cast<float>(mid_y + down * arm_x * std::sin(angle) * scale),
                                     .origin = {arm->width / 2.0f, arm->height / 2.0f},
                                     .rotation = static_cast<float>(down * ARM_TILT * tilt)});
    }
    const double squash = 0.16 * crouch * note_width;
    tex.draw_texture(note.get(), {.x = static_cast<float>(x),
                                  .y = static_cast<float>(y + note_y + squash / 2 + down * 20 * crouch * scale),
                                  .y2 = static_cast<float>(-squash)});
}

void NoteArc::Flight::draw(double y, double elapsed_ms, double duration_ms) const {
    const double progress = std::min(1.0, elapsed_ms / duration_ms);
    const auto [x_i, y_i] = point(progress);
    const auto draw_note = [&](bool fading) {
        if (progress < 1.0) {
            DrawTextureParams params{.x = static_cast<float>(x_i), .y = static_cast<float>(y + y_i)};
            if (fading) {
                params.fade = 1.0 - progress;
            }
            tex.draw_texture(note.get(), params);
        }
    };

    if (rainbow_arc) {
        if (big) {
            draw_rainbow_sparks(y, elapsed_ms, duration_ms);
        }
        if (arm) {
            draw_synchro(y, elapsed_ms);
            return;
        }
        if (balloon && rainbow) {
            draw_rainbow(y, elapsed_ms / duration_ms);
            return;
        }
    } else if (balloon) {
        if (!rainbow) {
            draw_note(false);
            return;
        }
        draw_rainbow(y, elapsed_ms / duration_ms);
    } else if (big && firework_frames > 0) {
        draw_fireworks(y, elapsed_ms, duration_ms);
    }
    draw_note(fade);
}
