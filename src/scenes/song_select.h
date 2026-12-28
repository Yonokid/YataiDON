#pragma once

#include <future>
#include <span>
#include <stop_token>

#include "../libs/gfx/color_utils.h"
#include "../libs/screen.h"
#include "../objects/game/song_info.h"
#include "../objects/game/transition.h"
#include "../objects/global/allnet_indicator.h"
#include "../objects/global/coin_overlay.h"
#include "../objects/global/indicator.h"
#include "../objects/global/timer.h"
#include "../objects/song_select/dan_transition.h"
#include "../objects/song_select/player.h"
#include "../objects/song_select/search_box.h"
#include "../objects/song_select/song_select_script.h"

class SongSelectScreen : public Screen {
protected:
    FadeAnimation* diff_fade_out = nullptr;
    std::unique_ptr<SongSelectScript> script;
    double last_lua_gc_ms = 0.0;
    TextureObject* t_song_num_bg = nullptr;

    SongSelectState state = SongSelectState::BROWSING;

    std::optional<Transition> game_transition;
    std::optional<DanTransition> dan_transition;
    CoinOverlay coin_overlay;
    AllNetIcon allnet_indicator;
    std::unique_ptr<Timer> select_timer;
    std::unique_ptr<Timer> diff_select_timer;
    std::unique_ptr<Indicator> indicator;
    Statistics cached_stats;
    std::stop_source stats_stop;
    std::future<Statistics> stats_future;
    std::stop_source download_stop;
    std::future<bool> song_download;

    std::unique_ptr<SongNum> song_num;

    std::unique_ptr<SongSelectPlayer> player;

    std::optional<DiffSortSelect> diff_sort_selector;
    std::pair<int, int> last_diff_sort = {-1, -1};
    int last_diff_order = 1;
    void apply_sort_window_result();
    void play_sort_motion();
    void update_selection_ui(double current_time, bool advance_timers);
    void update_diff_sort(double current_time);
    void start_search();
    void close_search_box();
    void on_selection_state_changed(SongSelectState previous, double current_time);

    std::optional<SearchBox> search_box;

    virtual void select_song(SongBox* song);
    void start_song_download(const fs::path& song);
    bool song_download_pending() const;
    virtual std::optional<Screens> on_download_failed();
    // The timer callbacks only flag the timeout: update() acts on it, since a callback must not move the
    // wheel or replace the timer that is calling it.
    virtual void on_select_timeout();
    void on_diff_select_timeout();
    bool select_timeout_pending = false;
    bool select_time_up = false; // the wheel countdown has run out: the song it lands on cannot be backed out of
    bool diff_select_timeout_pending = false;
    double timeout_moved_ms = -1e9; // the timeout put the cursor on a random song at this time
    double timeout_retry_ms = 0.0;
    int timeout_open_frames = 0;
    bool timeout_opened_folder = false;
    int timeout_failures = 0;
    static constexpr int TIMEOUT_TRIES = 5;
    static constexpr int SELECT_SECONDS = 100;
    static constexpr int PICK_FLOOR_SECONDS = 30;
    static constexpr int OPTIONS_GRACE_SECONDS = 10;
    bool back_refill_used = false; // backing out has restored the countdown once already
    bool options_grace_used = false;
    void resolve_select_timeout(double current_ms);
    void resolve_diff_select_timeout(double current_ms);
    void restart_select_timer(double current_ms, int seconds = SELECT_SECONDS);
    void lock_back_out();
    // Opens the song under the cursor once the select timeout has settled the wheel on one
    virtual SongSelectState select_on_timeout() { return player->select_song(); }
    virtual SongSelectPlayer* second_player() { return nullptr; }
    virtual void release_players() { player.reset(); }

    virtual void handle_input(double current_ms);
    void handle_touch();
    // Steps the wheel once per box pitch in `travel`, leaving the remainder in it.
    void step_wheel(float& travel);
    void fling_wheel(double now);
    std::optional<float> drag_start_x; // browsing drag: canvas position the wheel last stepped at
    float drag_last = 0.0f;            // last finger position along the wheel, for its speed
    double drag_last_ms = 0.0;
    float drag_velocity = 0.0f;  // px per ms
    float fling_velocity = 0.0f; // wheel momentum after a flick, px per ms
    float fling_travel = 0.0f;
    double fling_last_ms = 0.0;

    virtual void handle_input_browsing(double current_ms);
    virtual void handle_input_selecting();
    virtual void handle_input_diff_sorting();
    virtual void handle_input_search();

    void poll_song_jump(double current_ms);
    double last_jump_poll_ms = -1e9;

    virtual bool allows_second_player_join() { return true; }
    double join_request_ms = -1.0;
    PlayerNum join_existing_seat = PlayerNum::P1;
    bool awaiting_join_don_release = false;
    std::optional<Screens> poll_second_player_join(double current_ms);

    virtual void draw_overlays();
    virtual bool popup_open() { return player->neiro_selector.has_value() || player->modifier_selector.has_value(); }

    virtual bool hides_dan() { return tex.options[SCO::DISABLE_DAN] || tex.get_skin_config(SC::ENTRY_DAN) != nullptr; }
    virtual bool shows_ai_assigned() { return false; }
    virtual bool is_2p_screen() { return false; }
    virtual bool is_waiwai_screen() { return false; }
    virtual std::span<const std::string> other_mode_folders() const;
    virtual fs::path bgm_override() { return {}; }
    fs::path bgm_dir;
    bool bgm_is_box = false;
    void update_box_bgm();
    virtual Screens get_game_screen_target() { return Screens::GAME; }

public:
    TouchInput touch_input() const override { return TouchInput::SCREEN; }
    SongSelectScreen() : Screen("song_select") {}

    explicit SongSelectScreen(const std::string& name) : Screen(name) {}

    ~SongSelectScreen() override {
        stats_stop.request_stop();
        download_stop.request_stop();
    }

    std::span<const std::string> skipped_texture_subsets() const override { return other_mode_folders(); }
    std::span<const std::string> skipped_sound_subsets() const override { return other_mode_folders(); }

    void on_screen_start() override;
    Screens on_screen_end(Screens next_screen) override;
    // Practice replaces the select countdowns with its session timer
    virtual bool uses_session_timer() const { return false; }
    std::optional<Screens> update() override;
    void draw() override;
};
