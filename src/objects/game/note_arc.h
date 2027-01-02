#pragma once

#include <memory>
#include <optional>

#include "../../libs/file/script.h"
#include "../../libs/global_data.h"
#include "../../libs/parsers/tja.h"

// Drawn here, or by the skin's note_arc.lua if it has one.
class NoteArc : public LuaScript {
private:
    struct Flight {
        double sx, sy, ex, ey, c1x, c1y, c2x, c2y;
        double speed;
        double note_width = 0.0;
        double rainbow_x, rainbow_y;
        int firework_frames = 0;
        bool p2, big, balloon, rainbow_arc, fade;
        std::shared_ptr<TextureObject> note, firework, rainbow, arm;

        Flight(NoteType texture, bool big, bool balloon, bool p2, double start_x, double start_y, bool rainbow_arc,
               bool synchro, bool fade, const std::string& rare_key);
        std::pair<double, double> point(double progress) const;
        void draw(double y, double elapsed_ms, double duration_ms) const;
        void draw_rainbow(double y, double raw_progress) const;
        void draw_fireworks(double y, double elapsed_ms, double duration_ms) const;
        void draw_rainbow_sparks(double y, double elapsed_ms, double duration_ms) const;
        void draw_synchro(double y, double elapsed_ms) const;
    };
    std::optional<Flight> flight; // empty where the skin has a script

    bool is_balloon;
    int arc_duration{31};
    float current_progress{0};
    double elapsed_ms{0};
    bool note_finished_handled{false};
    double start_ms;
    int firework_frames = 0; // length of the trailing fireworks

    sol::protected_function fn_draw;

public:
    NoteType note_type;
    bool is_big;

    NoteArc(NoteType note_type, double current_ms, PlayerNum player_num, bool big, bool is_balloon, float start_x = 0,
            float start_y = 0, bool rainbow_arc = false, bool synchro = false, bool fade = false,
            const std::string& rare_key = {});

    void update(double current_ms);

    void draw(float y);

    bool is_finished() const;

    bool is_note_finished() const;
    bool consume_note_finished();
};
