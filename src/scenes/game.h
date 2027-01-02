#pragma once

#include <future>
#include <span>

#include "../libs/playback_clock.h"
#include "../libs/screen.h"
#include "../libs/video/video.h"
#include "../objects/game/pause_menu.h"
#include "../objects/game/player.h"
#include "../objects/game/result_transition.h"
#include "../objects/game/song_info.h"
#include "../objects/game/transition.h"
#include "../objects/global/allnet_indicator.h"

struct RemoteScoreSubmission;
struct PlayerData;

class GameScreen : public Screen {
protected:
    GameScreen(const std::string& name) : Screen(name) {}

    PlaybackClock clock;

    void update_gameplay(double current_ms);
    virtual void create_players();
    void apply_personal_best(Player& player);
    virtual float song_playback_rate() const { return 1.0f; }
    enum class AudioLoadMode {
        Sync,
        Async
    };

    enum class BackgroundNotification {
        Enabled,
        Disabled
    };

    void end_song(double end_time, double transition_delay, BackgroundNotification notification);
    void initialize_song_movie();
    void initialize_background();
    void set_session_song_info(PlayerNum player_num);
    void load_song_audio(AudioLoadMode mode);
    double song_start_ms() const;
    double audio_start_ms() const;
    void reset_playback();
    void reset_song_clock(double opening_delay_ms = 0.0);
    void start_lead_in();
    void restart_lead_in();
    void stop_song_audio();
    void unload_song();
    virtual void release_chart_resources() {}
    void pause_playback();
    void resume_playback(std::optional<double> chart_ms = std::nullopt);
    virtual PlayerNum restart_player_num() const { return global_data.player_num; }
    virtual Screens select_screen() const { return Screens::SONG_SELECT; }
    virtual Screens result_screen() const { return Screens::RESULT; }
    virtual bool is_online_battle() const { return false; }
    // The skin has an overlay that stands in for the background, so none is loaded. If the overlay then fails, the mode
    // calls initialize_background itself.
    virtual bool has_own_stage() const { return false; }

    PauseMenu pause_menu;
    bool pause_used = false;
    virtual bool result_recorded() const { return score_saved; }
    virtual void open_pause_menu();
    virtual void close_pause_menu();
    virtual bool restart_from_pause() { return restart_song(); }
    std::optional<Screens> update_pause_menu();
    std::vector<PauseMenu::Mode> switchable_modes() const;

public:
    TouchInput touch_input() const override { return TouchInput::DRUM; }
    GameScreen() : Screen("game") {}

    std::span<const std::string> skipped_texture_subsets() const override;

    double start_delay = 1000.0;
    bool song_started = false;
    bool score_saved = false;
    float bpm = 0.0f;

    std::optional<VideoPlayer> movie;
    std::optional<std::string> song_music;
    std::optional<SongParser> parser;
    std::string scene_preset;
    std::vector<std::unique_ptr<Player>> players;
    SongInfo song_info;
    std::optional<Transition> transition;
    ResultTransition result_transition;
    static constexpr double kFastResultTransitionDelayMs = 3000.0;
    AllNetIcon allnet_indicator;
    std::optional<Background> background;

    void on_screen_start() override;
    bool start_needs_sounds() const override { return false; }

    virtual PlayerNum scene_player_num() const { return global_data.player_num; }
    virtual std::string background_scene_preset() const { return scene_preset; }

    virtual Modifiers get_player_modifiers(PlayerNum pn);

    Screens on_screen_end(Screens next_screen) override;

    void load_hitsounds();

    virtual void initialize_chart(const fs::path& song);
    virtual std::string_view builtin_chart() const { return {}; }

    void start_song(double chart_ms);

    void poll_pending_song();
    void set_players_audio_end();

    [[nodiscard]] bool restart_song();

    void resync_song(double current_ms);

    static constexpr int SKIP_HITS = 10;
    PlayerNum skip_lane = PlayerNum::ALL;
    int skip_count = 0;
    int skip_last = -1;
    size_t skip_play_hits = 0;
    bool skipped = false;
    std::unique_ptr<OutlinedText> skip_text;
    sol::table skip_state, dan_state; // Lua background payloads, refilled every frame
    void init_skip();
    void update_skip();
    void poll_skip();
    void push_skip_state();
    void do_skip();
    void draw_skip();

    virtual std::optional<Screens> global_keys();

    void update_background(double current_ms);

    void save_score(const std::string& player_id, PlayerNum player_num);

    std::optional<Screens> update() override;

    virtual void draw_players();

    void draw_overlay(bool with_song_info = true);

    void draw() override;

private:
    void reward_score(const Player& player, const RemoteScoreSubmission& submission, const PlayerData& profile);

    void play_song_audio(double position_seconds);

    float paused_audio_time = 0.0f;
    std::future<std::string> pending_song_load;
};
