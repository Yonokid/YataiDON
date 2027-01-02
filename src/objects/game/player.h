#pragma once

#include <array>
#include <functional>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "../../libs/file/scripted_animation.h"
#include "../../libs/gfx/text.h"
#include "../../libs/judge.h"
#include "../../libs/network/network.h"
#include "../../libs/parsers/song_parser.h"
#include "../../libs/screen.h"
#include "../global/chara_3d.h"
#include "../global/nameplate.h"
#include "background.h"
#include "balloon_counter.h"
#include "branch_indicator.h"
#include "combo.h"
#include "combo_announce.h"
#include "drum_hit_effect.h"
#include "drumroll_counter.h"
#include "fireworks.h"
#include "gauge.h"
#include "gauge_hit_effect.h"
#include "gogo_time.h"
#include "judge_counter.h"
#include "judgment.h"
#include "kusudama_counter.h"
#include "lane_hit_effect.h"
#include "note_arc.h"
#include "score_counter.h"

namespace JudgePos {
    inline float X = 0.0f;
    inline float Y = 0.0f;
} // namespace JudgePos

// 82 is added to the screen_width to slightly boost the scroll speed;
// The correct value for 720p is 948px per 4 beats
inline float scroll_distance() {
    return tex.screen_width + 82 * tex.screen_scale - JudgePos::X;
}

class Player : public JudgeCore {
public:
    double end_time;
    float bpm;
    PlayerNum player_num;
    PlayerNum input_player; // whose drums play this lane: ALL for a solo #PAPAMAMA course
    static constexpr double NO_AUTOPLAY_HIT_YET = -1e18;
    double last_note_hit = NO_AUTOPLAY_HIT_YET;
    InputLog input_log;

    void allow_papamama();

    Player(std::optional<SongParser>& parser_ref, PlayerNum player_num_param, int difficulty_param, bool is_2p_param,
           const Modifiers& modifiers_param, std::string score_method_param = global_data.config->general.score_method);

    ~Player() override = default;

    std::optional<JudgeCounter> judge_counter;
    std::optional<Gauge> gauge;
    Gauge* dan_gauge = nullptr;
    Background* bg_hook = nullptr;

    Player* kusudama_partner = nullptr;
    Player* kusudama_owner() { return (kusudama_partner && is_2p) ? kusudama_partner : this; }
    // hit notes fly to this player's soul gauge: the bottom one only when two play (2P alone plays
    // on the top lane)
    PlayerNum arc_player() const { return (is_2p && kusudama_partner) ? PlayerNum::P2 : PlayerNum::P1; }
    std::unordered_set<long long> partner_times;
    bool linked(const Note& note) const {
        return note.partner && kusudama_partner && kusudama_partner->partner_times.contains(std::llround(note.hit_ms));
    }

    // Priority-based animation system
    enum class AnimState {
        DEFAULT,  // Priority 1: DON_MISS, DON_MISS6, DON_NORMAL, DON_SABI
        ON_DEMAND // Priority 2-3: Combo, gauge, balloon, etc.
    };

    struct SynchroArt {
        TextureObject* glow;
        TextureObject* arm[3];
        TextureObject* face[2];
    };
    std::optional<std::array<SynchroArt, 2>> synchro_art;
    std::unordered_set<long long> big_times;
    static long long big_key(const Note& note) {
        return std::llround(note.hit_ms) * 2 + (note.type == NoteType::KAT_L);
    }
    bool synchro(const Note& note) const {
        return synchro_art && kusudama_partner && (note.type == NoteType::DON_L || note.type == NoteType::KAT_L) &&
               kusudama_partner->big_times.contains(big_key(note));
    }
    std::vector<std::string> rare_keys;
    std::unordered_map<long long, int> rare_notes;
    unsigned rare_hit_mask = 0;
    void set_rare_notes(std::vector<std::string> keys, int count, uint64_t seed);
    int rare_order(const Note& note) const {
        if (rare_notes.empty() || note.type != NoteType::DON) {
            return -1;
        }
        auto it = rare_notes.find(std::llround(note.hit_ms));
        return it == rare_notes.end() ? -1 : it->second;
    }
    bool hide_gauge = false;
    bool in_gogo_time() const { return is_gogo_time; }
    bool hide_gogo_flame = false;
    bool hide_score_counter = false;
    bool hide_ending_anim = false;
    bool skip_ending_anim = false; // no clear/FC/fail animation at all, sounds included
    bool hide_judgment = false;    // the ring, flash and text over the judge circle
    bool rainbow_arc = false;
    bool fade_arc = false;
    // decides how autoplay lands each note; unset means every note is a Good
    std::function<Judgments(const Note&)> autoplay_judge;
    std::function<void(const Note&, Judgments)> on_note_judged;
    std::function<void(DrumType)> on_roll_hit; // a drumroll or balloon hit landed
    // AI battle: the lane hits rolls and balloons only through mirror_roll_hit
    bool mirrors_rolls = false;
    void mirror_roll_hit(DrumType drum_type, double current_ms);
    const std::unordered_map<int, int>& get_roll_hits() const { return roll_hits; }
    void hide_puchi();
    void hide_lane_badges() { show_lane_badges = false; }
    // AI battle: the AI lane's cover and background, no course mark and no plate (the skin draws the AI's)
    void use_lane_cover(const std::string& name);
    void use_ai_lane(bool show_name = false);

    void place_chara_on_stage(float x, float y);
    void move_stage_chara(float x, float y) { stage_chara = {x, y}; }
    void draw_stage_chara(float scale = 1.0f);
    void draw_arcs();

    std::optional<Note> get_first_note();

    ResultData get_result_score();
    // for the server's replay check (JudgeCore on the same chart and input log)
    JudgeParams judge_params() const;

    int get_good() const { return good_count; }
    int get_ok() const { return ok_count; }
    int get_bad() const { return bad_count; }
    std::optional<Judgments> get_note_judgment(int note_index) const {
        auto it = note_judgments.find(note_index);
        return it != note_judgments.end() ? std::optional<Judgments>(it->second) : std::nullopt;
    }
    std::optional<int> get_roll_hits(int head_index) const {
        auto it = roll_hits.find(head_index);
        return it != roll_hits.end() ? std::optional<int>(it->second) : std::nullopt;
    }
    bool is_auto_play() const { return modifiers.auto_play; }
    bool is_replay() const { return replay_active; }
    void set_personal_best(int score) { score_counter.set_best(score); }
    void load_replay(const InputLog& log) {
        replay_log = log;
        replay_cursor = 0;
        replay_active = true;
    }
    // a replay still arriving: notes past live_through_ms wait at the line instead of missing
    void start_live_replay() {
        load_replay({});
        live_through_ms = -std::numeric_limits<double>::infinity();
    }
    void append_replay(const InputLog& more, double through_ms) {
        replay_log.insert(replay_log.end(), more.begin(), more.end());
        live_through_ms = std::max(live_through_ms, through_ms);
    }
    void end_live_replay() { live_through_ms = std::numeric_limits<double>::infinity(); }
    void apply_replay_appearance(const PlayerData& pd);
    void use_costume(int cos_index);
    bool is_skip_enabled() const { return modifiers.skip; }
    void cut_to_end(double now, int prev_good = 0, int prev_ok = 0, int prev_bad = 0);
    bool was_skipped() const { return skipped_run; }
    const Modifiers& get_modifiers() const { return modifiers; }
    void set_auto_play(bool value) { modifiers.auto_play = value; }
    void reset_performance() {
        good_count = ok_count = bad_count = 0;
        combo = max_combo = 0;
        score = 0;
        total_drumroll = 0;
        hit_offset_sum_ms = 0.0;
        hit_offset_count = 0;
        recent_hit_offsets.clear();
        was_gauge_full = false;
        was_gauge_clear = false;
        miss_streak = 0;
        note_judgments.clear();
        roll_hits.clear();
        last_reported_score = -1;
        last_reported_gogo = -1;
        if (judge_counter) {
            judge_counter = JudgeCounter();
        }
    }
    int get_score() const { return score; }
    int get_max_combo() const { return max_combo; }
    int get_combo() const { return combo; }
    int get_total_drumroll() const { return total_drumroll; }
    int get_scissor_x() const {
        return lane_cover_tex_id ? virtual_to_screen_x(lane_cover_tex_id->scissor_right()) : 0;
    }
    void set_is_dan(bool v) { is_dan = v; }

    void reload_for_dan(std::optional<SongParser>& new_parser, int new_difficulty);

    void spawn_ending_anim(Background* background = nullptr);

    void seek_to(double resume_time);
    void set_audio_end(double chart_ms);

    void update(double ms_from_start, double current_ms, std::optional<Background>& background);

    void draw(double ms_from_start, float x, float y);

    void draw_practice(double ms_from_start, float x, float y, bool draw_notes_on);

    void draw_lyric(float y); // practice scene draws it after the large drums

    void draw_overlays(float y);
    void draw_offset_bar() const;
    void draw_shared_kusudama() {
        if (kusudama_counter.has_value() && kusudama_partner != nullptr) {
            draw_kusudama();
        }
    }
    void draw_kusudama();
    void draw_lane_cover(float y);

protected:
    std::optional<LaneHitEffect> lane_hit_effect;
    std::vector<std::unique_ptr<DrumHitEffect>> draw_drum_hit_list;
    TextureObject* lane_mark = nullptr; // drawn instead of the difficulty mark (tutorial wakaba)
    bool show_lane_name = true;         // auto icon / nameplate
    bool show_lane_badges = true;       // player icon (1P/2P) / modifier badges
    bool ai_lane = false;               // use_ai_lane

    struct AnimationEntry {
        AnimIndex index;
        AnimState state;
        int priority; // higher = more important
    };

    std::optional<AnimationEntry> default_state_anim;
    std::optional<AnimationEntry> on_demand_state_anim;

    // Apply animation with proper state management (use instead of chara->set_anim directly)
    // State and priority are looked up from ANIM_PRIORITY_TABLE in player.cpp
    void apply_anim(AnimIndex idx);
    void update_resolved_animation();
    void on_demand_anim_finished();
    static std::pair<AnimState, int> lookup_anim_priority(AnimIndex idx);

private:
    bool skipped_run = false;
    bool replay_active = false;
    InputLog replay_log;
    size_t replay_cursor = 0;
    double live_through_ms = std::numeric_limits<double>::infinity();
    bool is_dan{false};
    int visual_offset;
    std::string score_method;
    std::optional<SongParser> parser;
    int course; // as numbered in the chart; load_chart() may judge it as another difficulty
    Nameplate nameplate;
    std::unique_ptr<Chara3D> chara;

    int last_reported_score = -1; // last value sent to Background::handle_score
    int last_reported_gogo = -1;  // background handle_gogo edge detection

    float judge_x{0};
    float judge_y{0};
    std::pair<double, int> last_jpos_key{-1e300, -1}; // (start_time, seq) of the newest #JPOSSCROLL applied

    bool is_gogo_time{false};
    bool was_gauge_full = false;
    bool was_gauge_clear = false;
    bool tinted_miss_streak = false;
    bool tinted_rainbow = false;
    int miss_streak = 0;
    double last_balloon_hit_ms = 0;
    bool balloon_idle = false;
    bool chara_at_balloon() const;
    bool kusu_anim = false;
    bool beside_kusudama = false;
    void end_kusu_anim(AnimIndex anim = AnimIndex::DON_KUSU1P_FAILURE);
    std::optional<std::array<float, 3>> kusudama_chara_pos();
    AnimIndex rest_anim() const;
    void on_miss();
    Side autoplay_hit_side{Side::LEFT};
    double last_subdivision{-1};
    bool balloon_popped = false;

    std::deque<Note> barlines;

    std::deque<Note> draw_note_list;
    std::vector<Note> draw_note_buffer;

    std::deque<TimelineObject> timeline;
    std::vector<TimelineObject> timeline_buffer;

    double last_drumroll_color_time = -1e300;

    std::shared_ptr<OutlinedText> current_lyric;
    std::unordered_map<std::string, std::shared_ptr<OutlinedText>> lyric_labels;
    std::shared_ptr<OutlinedText> make_lyric_label(const std::string& lyric) const;
    Background* ending_background = nullptr;
    bool practice_lyric = false;

    void play_drum_sound(DrumType type);
    std::string don_hitsound;
    std::string kat_hitsound;

    TextureObject* lane_cover_tex_id = nullptr;
    TextureObject* lane_icon_tex_id = nullptr;
    TextureObject* note_tex_ids[11] = {};

    void init_player_textures();
    void init_branch_indicator();

    TextureObject* t_lane_background = nullptr;
    TextureObject* t_ai_lane_background = nullptr;
    TextureObject* t_lane_hit_circle = nullptr;
    TextureObject* t_dan_lane_cover = nullptr;
    TextureObject* t_drum = nullptr;
    TextureObject* t_lane_difficulty = nullptr;
    std::array<std::unique_ptr<OutlinedText>, 7> lane_course_names;
    TextureObject* t_timer = nullptr;
    TextureObject* t_auto_icon = nullptr;
    TextureObject* t_lane_score_cover = nullptr;
    TextureObject* t_mod_shinuchi = nullptr;
    std::vector<TextureObject*> t_badges;

    TextureObject* t_notes_0 = nullptr;
    TextureObject* t_notes_8 = nullptr;
    TextureObject* t_notes_9 = nullptr;
    TextureObject* t_notes_10 = nullptr;
    TextureObject* t_moji = nullptr;
    TextureObject* t_tetunagi[2] = {};
    TextureObject* t_tetunagi_arm = nullptr;
    TextureObject* t_kusudama_star = nullptr;
    TextureObject* t_moji_drumroll_mid = nullptr;
    TextureObject* t_drumroll_big_tail = nullptr;
    TextureObject* t_drumroll_tail = nullptr;

    std::vector<Judgment> draw_judge_list;
    std::vector<GaugeHitEffect> gauge_hit_effect;
    std::vector<NoteArc> draw_arc_list;
    float arc_y = 0;
    std::optional<std::pair<float, float>> stage_chara;
    Combo combo_display;
    std::optional<DrumrollCounter> drumroll_counter;
    std::optional<BalloonCounter> balloon_counter;
    std::optional<KusudamaCounter> kusudama_counter;
    ScoreCounter score_counter;
    std::optional<GogoTime> gogo_time;
    std::optional<Fireworks> fireworks;
    ScrollType scroll_type = ScrollType::NMSCROLL;
    TempoMap tempo_map;
    std::optional<double> audio_end_ms;
    std::optional<ComboAnnounce> combo_announce;
    std::optional<ScriptedAnimation> papamama_popup;
    std::optional<BranchIndicator> branch_indicator;
    std::optional<ScriptedAnimation> ending_anim;

    void reset_chart();

    void handle_timeline(double ms_from_start);
    void handle_timeline_entry(double ms_from_start, int buffer_index);

    void play_replay_hits(double ms_from_start, double current_ms);

    double autoplay_subdivision(double ms_from_start) const;
    void autoplay_manager(double ms_from_start, double current_ms, std::optional<Background>& background);

    float get_position_x(const Note& note, double current_ms);

    float get_position_y(const Note& note, double current_ms);

    void handle_gogotime(double ms_from_start, const TimelineObject& timeline_object, int buffer_index);
    void handle_judgeposition(double ms_from_start, const TimelineObject& timeline_object, int buffer_index);
    void handle_bpmchange(double ms_from_start, const TimelineObject& timeline_object, int buffer_index);
    void handle_lyric(double ms_from_start, const TimelineObject& timeline_object, int buffer_index);
    void handle_camera(double ms_from_start, const TimelineObject& timeline_object, int buffer_index);
    void update_camera(double ms_from_start);
    std::vector<TimelineObject> camera_eases; // running #CAM*START..END events (P1 only)

    void draw_note_manager(double current_ms);

    void on_judgment(const Note& note, Judgments judgment, std::optional<DrumType> hit_drum) override;
    void on_note_correct(const Note& note, double current_ms) override;
    void on_score_popup(int amount, bool tick) override;
    void on_drumroll_hit(DrumType drum_type, double current_ms) override;
    void on_balloon_start() override;
    void on_balloon_hit(const Note& balloon, double current_ms, bool popped) override;
    void on_balloon_missed() override;
    void on_kusudama_hit(JudgeCore* owner, int total, double current_ms, bool popped) override;
    void on_branch_merged(BranchDifficulty chosen, const std::deque<Note>& notes, const NoteList& section) override;
    JudgeCore* judge_partner() override { return kusudama_partner; }

    void drumroll_counter_manager(double current_ms);

    void balloon_counter_manager(double current_ms);

    void kusudama_counter_manager(double current_ms);

protected:
    virtual void spawn_hit_effects(DrumType drum_type, Side side);
    virtual void handle_input(double ms_from_start, double current_ms, std::optional<Background>& background);

private:
    void draw_bar(double current_ms, float y, const Note& bar);

    void draw_drumroll(double current_ms, float y, const Note& head, int current_eighth, bool moji_pass);

    void draw_balloon(double current_ms, float y, const Note& head, int current_eighth, bool moji_pass);

    void draw_notes(double current_ms, float y);
    void draw_kusudama_stars(double current_ms, float cx, float cy);
    void draw_tetunagi(double current_ms, const Note& note, float x, float y, int current_eighth);
    void draw_synchro(double current_ms, const Note& note, float cx, float cy, int current_eighth);
    int miss_arm_frame(double current_ms, const Note& note) const;

    void draw_song_timer(double current_ms, float y);

    void draw_modifiers(float y);
    void draw_lane_course_name(int frame, int index, float y);
};
