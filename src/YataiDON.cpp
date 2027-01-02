#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iostream>

#include "libs/asset_cache.h"
#include "libs/audio/audio.h"
#include "libs/file/filesystem.h"
#include "libs/file/logging.h"
#include "libs/file/script.h"
#include "libs/gfx.h"
#include "libs/gfx/camera_utils.h"
#include "libs/gfx/text.h"
#include "libs/global_data.h"
#include "libs/input/ime_ui.h"
#include "libs/input/input.h"
#include "libs/math/animation.h"
#include "libs/network/network.h"
#include "libs/network/updater.h"
#ifdef YATAIDON_HAS_DISCORD
#include "libs/optional/discord_rpc.h"
#endif
#include "libs/parsers/song_parser.h"
#include "libs/profiler.h"
#include "libs/screen.h"
#include "libs/song_library_loader.h"
#include "libs/video/webcam.h"
#include "platform/platform.h"
#include "platform/platform_emscripten.h"
#include "platform/platform_ios.h"
#include "platform/platform_windows.h"

// On iOS SDL must own main() to start UIKit before SDL_Init(VIDEO) can succeed.
#if defined(PLATFORM_ANDROID) || defined(YATAIDON_PLATFORM_IOS)
#include "libs/gfx/sdl_main_compat.h"
#endif

#include "libs/notify.h"
#include "objects/global/debug_menu.h"
#include "objects/global/fps_counter.h"
#include "objects/global/practice_timer.h"
#include "objects/global/toast.h"
#include "objects/song_select/file_navigator/navigator.h"
#include "scenes/ai_battle.h"
#include "scenes/battle.h"
#include "scenes/campaign.h"
#include "scenes/dan_result.h"
#include "scenes/dan_select.h"
#include "scenes/entry.h"
#include "scenes/game.h"
#include "scenes/game_2p.h"
#include "scenes/game_dan.h"
#include "scenes/game_over.h"
#include "scenes/game_practice.h"
#include "scenes/input_cali.h"
#include "scenes/input_test.h"
#include "scenes/kinotake_result.h"
#include "scenes/loading.h"
#include "scenes/onboarding.h"
#include "scenes/online_battle.h"
#include "scenes/replay_viewer.h"
#include "scenes/result.h"
#include "scenes/result_2p.h"
#include "scenes/retry_game.h"
#include "scenes/reward_shop.h"
#include "scenes/settings.h"
#include "scenes/song_files.h"
#include "scenes/song_select.h"
#include "scenes/song_select_2p.h"
#include "scenes/song_select_practice.h"
#include "scenes/title.h"
#include "scenes/total_result.h"
#include "scenes/tutorial.h"
#include "scenes/waiwai.h"

void draw_outer_border(int screen_width, int screen_height, Color last_color) {
    draw_rectangle(-screen_width, 0, screen_width, screen_height, last_color);
    draw_rectangle(screen_width, 0, screen_width, screen_height, last_color);
    draw_rectangle(0, -screen_height, screen_width, screen_height, last_color);
    draw_rectangle(0, screen_height, screen_width, screen_height, last_color);
    draw_rectangle(-screen_width, -screen_height, screen_width, screen_height, last_color);
    draw_rectangle(screen_width, -screen_height, screen_width, screen_height, last_color);
    draw_rectangle(-screen_width, screen_height, screen_width, screen_height, last_color);
    draw_rectangle(screen_width, screen_height, screen_width, screen_height, last_color);
}

static void draw_skin_update_status() {
    const Updater::Status st = skin_updater.snapshot();
    if (!st.running) {
        return;
    }

    const int size = static_cast<int>(20.0f * global_tex.screen_scale);
    const float x = static_cast<float>(size);
    float y = static_cast<float>(size) * 2.0f;

    std::string skin_line =
        st.current_skin.empty() ? "Checking for skin updates..." : "Updating skin: " + st.current_skin;
    if (!st.current_skin.empty() && st.files_total > 0) {
        skin_line += " (" + std::to_string(st.files_done) + " / " + std::to_string(st.files_total) + " files)";
    }
    Font skin_font = font_manager.get_font(skin_line, size);
    draw_text_ex(skin_font, skin_line.c_str(), Vec2{x, y}, static_cast<float>(size), 1.0f, Color::YELLOW);

    if (!st.current_file.empty()) {
        y += static_cast<float>(size);
        Font file_font = font_manager.get_font(st.current_file, size);
        draw_text_ex(file_font, st.current_file.c_str(), Vec2{x, y}, static_cast<float>(size), 1.0f, Color::WHITE);
    }
}

static void notify_skin_update_finished() {
    static bool was_running = false;
    const Updater::Status st = skin_updater.snapshot();
    if (was_running && !st.running && st.any_updated && st.failed.empty()) {
        notify("Skin updates installed");
    }
    was_running = st.running;
}

[[noreturn]] static void exit_now(int code) {
    std::cout.flush();
    std::cerr.flush();
    if (auto logger = spdlog::default_logger()) {
        logger->flush();
    }
    std::_Exit(code);
}

static std::filesystem::path path_from_arg(const std::string& arg) {
#ifdef _WIN32
    return win32_path_from_utf8(arg);
#else
    try {
        return std::filesystem::path(arg);
    } catch (const std::exception&) {
        return {};
    }
#endif
}

Screens check_args(int argc, char* argv[], const std::filesystem::path& start_dir) {
    if (argc == 1) {
        return Screens::LOADING;
    }

    std::string song_path;
    std::optional<int> difficulty;
    bool auto_play = false;
    bool practice = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if (arg == "--auto") {
            auto_play = true;
        } else if (arg == "--practice") {
            practice = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: " << argv[0] << " <song_path> [difficulty] [--auto] [--practice]\n";
            std::cout << "  song_path   : Path to the TJA song file\n";
            std::cout << "  difficulty  : Difficulty level (optional, defaults to max difficulty)\n";
            std::cout << "  --auto      : Enable auto mode\n";
            std::cout << "  --practice  : Start in practice mode\n";
            exit_now(0);
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Error: Unknown option: " << arg << "\n";
            exit_now(1);
        } else if (song_path.empty()) {
            song_path = arg;
        } else if (!difficulty.has_value()) {
            try {
                size_t pos = 0;
                int value = std::stoi(arg, &pos);
                if (pos != arg.size()) {
                    throw std::invalid_argument(arg);
                }
                difficulty = value;
            } catch (const std::exception& e) {
                std::cerr << "Error: Invalid difficulty value: " << arg << "\n";
                exit_now(1);
            }
        } else {
            std::cerr << "Error: Unexpected extra argument: " << arg << "\n";
            exit_now(1);
        }
    }

    if (song_path.empty()) {
        std::cerr << "Error: song_path is required\n";
        std::cerr << "Use --help for usage information\n";
        exit_now(1);
    }

    std::filesystem::path path = path_from_arg(song_path);
    if (path.empty()) {
        std::cerr << "Error: Song path could not be interpreted: " << song_path << "\n";
        exit_now(1);
    }
    std::error_code path_ec;
    if (std::filesystem::exists(start_dir / path, path_ec)) {
        path = start_dir / path;
    }
    if (!std::filesystem::exists(path, path_ec) || path_ec) {
        std::cerr << "Error: Song file not found: " << song_path << "\n";
        exit_now(1);
    }

    {
        std::error_code abs_ec;
        std::filesystem::path abs = std::filesystem::absolute(path, abs_ec);
        if (!abs_ec) {
            path = abs;
        }
    }
    SongParser tja = [&] -> SongParser {
        try {
            return SongParser(path);
        } catch (const std::exception& e) {
            std::cerr << "Error: Failed to parse song file: " << e.what() << "\n";
            exit_now(1);
        }
    }();

    int selected_difficulty;
    if (difficulty.has_value()) {
        auto& course_data = tja.metadata.course_data;
        if (!course_data.contains(difficulty.value())) {
            std::cerr << "Error: Invalid difficulty: " << difficulty.value() << ". Available: ";
            for (const auto& [key, value] : course_data) {
                std::cerr << key << " ";
            }
            std::cerr << "\n";
            exit_now(1);
        }
        selected_difficulty = difficulty.value();
    } else {
        if (tja.metadata.course_data.empty()) {
            selected_difficulty = static_cast<int>(Difficulty::EASY);
        } else {
            selected_difficulty = tja.metadata.course_data.rbegin()->first;
        }
    }

    Screens current_screen = practice ? Screens::GAME_PRACTICE : Screens::GAME;
    const auto player_index = static_cast<int>(PlayerNum::P1);
    global_data.session_data[player_index].selected_song = std::move(path);
    global_data.session_data[player_index].selected_difficulty = selected_difficulty;
    try {
        global_data.session_data[player_index].song_hash = tja.get_diff_hash(selected_difficulty);
    } catch (const std::exception& e) {
        std::cerr << "Error: Failed to parse song file: " << e.what() << "\n";
        exit_now(1);
    }
    if (auto_play) {
        global_data.force_auto_play = true;
    }

    return current_screen;
}

struct LoopState {
    std::unordered_map<Screens, std::unique_ptr<Screen>> screens;
    Screens current_screen = Screens::LOADING;
    Camera2D camera;
    std::chrono::steady_clock::duration target_duration =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / 60.0));
    std::chrono::time_point<std::chrono::steady_clock> next_frame_time = std::chrono::steady_clock::now();
    FPSCounter fps_counter;
    std::unique_ptr<Toast> toast;
    Color last_color = Color::BLACK;
    double screen_fade_start = 0.0;
};

static bool screen_fade_applies(Screens from, Screens to) {
    switch (to) {
    case Screens::GAME:
    case Screens::GAME_2P:
    case Screens::GAME_DAN:
    case Screens::TUTORIAL:
    case Screens::GAME_PRACTICE:
    case Screens::AI_GAME:
    case Screens::AI_RESULT:
    case Screens::BATTLE_GAME:
    case Screens::BATTLE_RESULT:
    case Screens::ONLINE_GAME:
    case Screens::ONLINE_RESULT:
    case Screens::RESULT:
    case Screens::RESULT_2P:
    case Screens::WAIWAI_GAME:
    case Screens::WAIWAI_RESULT:
    case Screens::DAN_RESULT:
        return false;
    default:
        break;
    }
    if (from == Screens::LOADING) {
        return false;
    }
    if (from == Screens::SONG_SELECT && to == Screens::DAN_SELECT) {
        return false;
    }
    if (from == Screens::ENTRY && to == Screens::DAN_SELECT) {
        return false;
    }
    return true;
}

static LoopState* g_loop = nullptr;
double g_frame_ms = 0.0;

template<typename T>
static std::unique_ptr<Screen> make_screen() {
    return std::make_unique<T>();
}

static std::unique_ptr<Screen> make_game_screen() {
    return global_data.replay_viewer ? make_screen<ReplayViewerScreen>() : make_screen<GameScreen>();
}

static void populate_screens(std::unordered_map<Screens, std::unique_ptr<Screen>>& screens,
                             std::optional<Screens> except = std::nullopt) {
    static constexpr struct {
        Screens id;
        std::unique_ptr<Screen> (*create)();
    } factories[] = {
        {Screens::ENTRY, make_screen<EntryScreen>},
        {Screens::TITLE, make_screen<TitleScreen>},
        {Screens::SONG_SELECT, make_screen<SongSelectScreen>},
        {Screens::SONG_SELECT_2P, make_screen<SongSelect2PScreen>},
        {Screens::WAIWAI_SONG_SELECT, make_screen<WaiwaiSongSelectScreen>},
        {Screens::WAIWAI_GAME, make_screen<WaiwaiGameScreen>},
        {Screens::WAIWAI_RESULT, make_screen<WaiwaiResultScreen>},
        {Screens::WAIWAI_TUTORIAL, make_screen<WaiwaiTutorialScreen>},
        {Screens::WAIWAI_RETRY_GAME, make_screen<WaiwaiRetryGameScreen>},
        {Screens::AI_SELECT, make_screen<AISongSelectScreen>},
        {Screens::AI_GAME, make_screen<AIGameScreen>},
        {Screens::AI_RESULT, make_screen<AIResultScreen>},
        {Screens::BATTLE_SELECT, make_screen<BattleSongSelectScreen>},
        {Screens::BATTLE_GAME, make_screen<BattleGameScreen>},
        {Screens::BATTLE_RESULT, make_screen<BattleResultScreen>},
        {Screens::ONLINE_SELECT, make_screen<OnlineSongSelectScreen>},
        {Screens::ONLINE_GAME, make_screen<OnlineGameScreen>},
        {Screens::ONLINE_RESULT, make_screen<OnlineResultScreen>},
        {Screens::LOADING, make_screen<LoadingScreen>},
        {Screens::GAME, make_game_screen},
        {Screens::GAME_2P, make_screen<Game2PScreen>},
        {Screens::GAME_PRACTICE, make_screen<PracticeGameScreen>},
        {Screens::PRACTICE_SELECT, make_screen<PracticeSongSelectScreen>},
        {Screens::RESULT, make_screen<ResultScreen>},
        {Screens::RESULT_2P, make_screen<Result2PScreen>},
        {Screens::DAN_SELECT, make_screen<DanSelectScreen>},
        {Screens::GAME_DAN, make_screen<DanGameScreen>},
        {Screens::DAN_RESULT, make_screen<DanResultScreen>},
        {Screens::SETTINGS, make_screen<SettingsScreen>},
        {Screens::INPUT_CALI, make_screen<InputCaliScreen>},
        {Screens::GAME_OVER, make_screen<GameOverScreen>},
        {Screens::INPUT_TEST, make_screen<InputTestScreen>},
        {Screens::SONG_FILES, make_screen<SongFilesScreen>},
        {Screens::RETRY_GAME, make_screen<RetryGameScreen>},
        {Screens::ONBOARDING, make_screen<OnboardingScreen>},
        {Screens::TUTORIAL, make_screen<TutorialScreen>},
        {Screens::CAMPAIGN, make_screen<CampaignScreen>},
        {Screens::KINOTAKE_RESULT, make_screen<KinotakeResultScreen>},
        {Screens::TOTAL_RESULT, make_screen<TotalResultScreen>},
        {Screens::REWARD_SHOP, make_screen<RewardShopScreen>},
    };

    for (const auto& [id, create] : factories) {
        if (except != id) {
            screens[id] = create();
        }
    }
}

void drop_other_screens_for_skin_reload() {
    if (!g_loop) {
        return;
    }
    g_loop->toast.reset(); // holds Lua refs; must die before the state does
    for (auto it = g_loop->screens.begin(); it != g_loop->screens.end();) {
        if (it->first != g_loop->current_screen) {
            it = g_loop->screens.erase(it);
        } else {
            ++it;
        }
    }
}

void reload_skin_screens() {
    if (!g_loop) {
        return;
    }
    populate_screens(g_loop->screens, g_loop->current_screen);
}

void reload_current_screen_scripts() {
    if (!g_loop) {
        return;
    }
    // Every screen holds sol::tables created by the state we are about to replace,
    // and the navigator keeps its own Lua-backed boxes across screens.
    g_loop->screens.clear();
    g_loop->toast.reset();
    navigator.reset_for_skin_reload();
    PracticeTimer::end_session();
    script_manager.shutdown();
    script_manager.init(fs::path("Skins") / global_data.config->paths.skin / "Scripts");
    populate_screens(g_loop->screens);
}

static void apply_pending_skin_reload() {
    if (!global_data.skin_reload_pending) {
        return;
    }
    global_data.skin_reload_pending = false;
    spdlog::info("Reloading for this credit: skin {}, language {}", global_data.config->paths.skin.string(),
                 global_data.config->general.language);
    g_loop->screens.clear();
    g_loop->toast.reset();
    try {
        load_skin();
    } catch (const std::exception& e) {
        // The folder is there but unusable: lose the account's skin rather than the cabinet.
        spdlog::error("Skin reload failed ({}); falling back to the instance skin", e.what());
        revert_user_appearance();
        global_data.skin_reload_pending = false;
        load_skin();
    }
    populate_screens(g_loop->screens);
}

static std::chrono::steady_clock::duration frame_duration(double fps) {
    return fps > 0.0 ? std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                           std::chrono::duration<double>(1.0 / fps))
                     : std::chrono::steady_clock::duration::zero();
}

#ifdef YATAIDON_HAS_DISCORD
static DiscordActivity discord_activity(Screens screen) {
    const SessionData& sd = global_data.session_data[global_data.player_num == PlayerNum::P2 ? 2 : 1];
    const auto playing = [&sd](const std::string& mode) {
        static constexpr const char* NAMES[] = {"Easy", "Normal", "Hard", "Oni", "Ura", "Tower"};
        std::string course;
        if (sd.selected_difficulty >= 0 && sd.selected_difficulty < static_cast<int>(std::size(NAMES))) {
            course = NAMES[sd.selected_difficulty];
            if (sd.song_level > 0) {
                course += " ★" + std::to_string(sd.song_level);
            }
        }
        const std::string separator = mode.empty() || course.empty() ? "" : " · ";
        const std::string url = sd.song_hash.empty() ? "" : "https://yataidon.tjadataba.se/songs/" + sd.song_hash;
        return DiscordActivity{sd.song_title, mode + separator + course, true, url};
    };

    switch (screen) {
    case Screens::GAME:
        return playing("");
    case Screens::GAME_2P:
        return playing("2 Players");
    case Screens::GAME_PRACTICE:
        return playing("Practice");
    case Screens::AI_GAME:
        return playing("AI Battle");
    case Screens::BATTLE_GAME:
        return playing("Enso Battle");
    case Screens::ONLINE_GAME:
        return playing("Online Battle");
    case Screens::WAIWAI_GAME:
        return playing("Waiwai");
    case Screens::GAME_DAN:
        return {sd.song_title, "Dan-i Dojo", true};
    case Screens::TUTORIAL:
    case Screens::WAIWAI_TUTORIAL:
        return {"Tutorial", ""};
    case Screens::SONG_SELECT:
        return {"Selecting a song", ""};
    case Screens::SONG_SELECT_2P:
        return {"Selecting a song", "2 Players"};
    case Screens::PRACTICE_SELECT:
        return {"Selecting a song", "Practice"};
    case Screens::AI_SELECT:
        return {"Selecting a song", "AI Battle"};
    case Screens::BATTLE_SELECT:
        return {"Selecting a song", "Enso Battle"};
    case Screens::ONLINE_SELECT:
        return {"Selecting a song", "Online Battle"};
    case Screens::WAIWAI_SONG_SELECT:
        return {"Selecting a song", "Waiwai"};
    case Screens::DAN_SELECT:
        return {"Selecting a song", "Dan-i Dojo"};
    case Screens::RESULT:
        return {"Results", ""};
    case Screens::RESULT_2P:
        return {"Results", "2 Players"};
    case Screens::AI_RESULT:
        return {"Results", "AI Battle"};
    case Screens::BATTLE_RESULT:
        return {"Results", "Enso Battle"};
    case Screens::ONLINE_RESULT:
        return {"Results", "Online Battle"};
    case Screens::WAIWAI_RESULT:
        return {"Results", "Waiwai"};
    case Screens::DAN_RESULT:
        return {"Results", "Dan-i Dojo"};
    default:
        return {"In menus", ""};
    }
}

// Song info is filled in by a screen's start, so only call this for a started screen.
static void update_discord_presence(Screens screen) {
    static double last_update_ms = -1e9;
    if (g_frame_ms - last_update_ms < 2000.0) {
        return;
    }
    last_update_ms = g_frame_ms;
    if (global_data.config->general.discord_rpc) {
        discord_update(discord_activity(screen));
    } else {
        discord_shutdown();
    }
}
#endif

static void save_screenshot(Screens screen) {
    Image image = load_image_from_screen();
    if (!image.data) {
        spdlog::error("Screenshot failed: the backend returned no image");
        return;
    }
    if (screen == Screens::RESULT && tex.options[SCO::CROP_RESULT_SCREENSHOT]) {
        const auto image_width = static_cast<float>(image.width);
        const auto crop_height = static_cast<float>(image.height / 2);
        Image top = image_from_image(image, {0, 0, image_width, crop_height});
        unload_image(image);
        image = top;
    }
    const PlayerNum p = global_data.player_num == PlayerNum::P2 ? PlayerNum::P2 : PlayerNum::P1;
    const SessionData& sd = global_data.session_data[static_cast<int>(p)];
    const std::time_t now = std::time(nullptr);
    char date[32];
    std::strftime(date, sizeof(date), "%Y-%m-%d_%H-%M-%S", std::localtime(&now));
    std::string name = std::string(date) + "_" + sd.song_title + "_" + std::to_string(sd.selected_difficulty);
    for (char& c : name) {
        if (c == ' ' || std::strchr("/\\:*?\"<>|", c)) {
            c = '_';
        }
    }
    std::error_code ec;
    fs::create_directories("Screenshots", ec);
    const std::string path = "Screenshots/" + name + ".png";
    if (export_image(image, path.c_str())) {
        spdlog::info("Screenshot saved: {}", path);
    } else {
        spdlog::error("Screenshot failed: {}", path);
    }
    unload_image(image);
}

static void run_frame() {
    PROFILE_FRAME();
    PROFILE_SCOPE();
    LoopState& L = *g_loop;
    // Settings can change the target frame rate while running; the platform may adjust it
    // (written back so settings show what is in effect).
    static int applied_fps = global_data.config->video.target_fps;
    if (global_data.config->video.target_fps != applied_fps) {
        applied_fps = global_data.config->video.target_fps =
            platform_apply_target_fps(global_data.config->video.target_fps);
        L.target_duration = frame_duration(applied_fps);
        L.next_frame_time = std::chrono::steady_clock::now();
    }

    g_frame_ms = get_current_ms();
    L.fps_counter.update();

    platform_poll_input();
    poll_input_events();
    if (platform_is_suspended()) {
        return;
    }
#ifndef YATAIDON_INPUT_THREAD
    poll_keyboard_once(); // no input thread polling it
#endif
    poll_touch_once();

    apply_queued_window_resize();

    const auto hotkey_pressed = [](int key) { return check_key_pressed(key) && !is_text_input_key(key); };
    if (hotkey_pressed(global_data.config->keys.fullscreen_key)) {
        toggle_fullscreen();
        spdlog::info("Toggled fullscreen");
    } else if (hotkey_pressed(global_data.config->keys.borderless_key)) {
        toggle_borderless_windowed();
        spdlog::info("Toggled borderless windowed mode");
    }

    apply_pending_skin_reload();
    audio.reopen_lost_output(g_frame_ms);

    { // new sol metatables (see ScriptManager::refresh_method_cache)
        static double last_method_cache_ms = 0.0;
        if (g_frame_ms - last_method_cache_ms > 1000.0) {
            last_method_cache_ms = g_frame_ms;
            script_manager.refresh_method_cache();
        }
    }

    L.camera = compute_camera2d(tex.screen_width, tex.screen_height);
    if (!global_data.skinless) {
        if (!L.toast && script_manager.has_lua_script("toast")) {
            L.toast = std::make_unique<Toast>();
        }
        if (L.toast) {
            L.toast->update(g_frame_ms);
        }
        notify_skin_update_finished();
        if (!global_data.replay_viewer) {
            debug_menu.update(L.camera);
        }
    }

    begin_drawing();

    if (global_data.camera.border_color != L.last_color) {
        clear_background(global_data.camera.border_color);
        L.last_color = global_data.camera.border_color;
    }

    begin_mode_2d(L.camera);
    begin_blend_mode(blend_mode::CUSTOM_SEPARATE);

    auto screen_it = L.screens.find(L.current_screen);
    Screen* screen = (screen_it != L.screens.end()) ? screen_it->second.get() : nullptr;
    if (!screen) {
        static Screens last_logged_screen = L.current_screen;
        static double last_log_ms = -1e9;
        if (L.current_screen != last_logged_screen || g_frame_ms - last_log_ms > 1000.0) {
            spdlog::error("Active screen {} is not available, attempting recovery", L.current_screen);
            last_logged_screen = L.current_screen;
            last_log_ms = g_frame_ms;
        }
        populate_screens(L.screens);
        screen_it = L.screens.find(L.current_screen);
        screen = (screen_it != L.screens.end()) ? screen_it->second.get() : nullptr;
    }
    if (!screen) {
        end_blend_mode();
        end_mode_2d();
        end_drawing();
        return;
    }

    network.update(g_frame_ms);
    std::optional<Screens> next_screen;
    {
        PROFILE_SCOPE_N("screen update");
        PROFILE_ZONE_TEXT(screen->screen_name);
        if (screen->in_game_over()) {
            // The game over overlay plays over the live host screen: keep the host updating so it is
            // not frozen under the overlay, and stay in the scene until the overlay finishes.
            screen->update();
            next_screen = screen->update_game_over();
        } else {
            next_screen = screen->update();
        }
    }
    sync_text_input();
#ifdef YATAIDON_HAS_DISCORD
    if (screen->screen_init && !next_screen.has_value()) {
        update_discord_presence(L.current_screen);
    }
#endif

    if (debug_menu.reload_scripts) {
        debug_menu.reload_scripts = false;
        clear_asset_caches(); // re-read the skin from disk, so edits show up
        screen->on_screen_end(L.current_screen);
        reload_current_screen_scripts();
        screen_it = L.screens.find(L.current_screen);
        screen = (screen_it != L.screens.end()) ? screen_it->second.get() : nullptr;
        if (!screen) {
            end_blend_mode();
            end_mode_2d();
            end_drawing();
            return;
        }
    }

    if (!next_screen.has_value() && debug_menu.requested_screen.has_value()) {
        clear_asset_caches(); // a debug jump re-reads the skin from disk, so edits show up
        next_screen = screen->on_screen_end(debug_menu.requested_screen.value());
        debug_menu.requested_screen.reset();
    }

    if (screen->screen_init) {
        PROFILE_SCOPE_N("screen draw");
        PROFILE_ZONE_TEXT(screen->screen_name);
        screen->_do_draw();
    }
    if (L.screen_fade_start > 0.0) {
        const SkinInfo* fade_cfg = tex.get_skin_config(SC::SCREEN_FADE_MS);
        const double dur = (fade_cfg && fade_cfg->x > 0) ? fade_cfg->x : 500.0;
        const double t = (g_frame_ms - L.screen_fade_start) / dur;
        if (t >= 1.0) {
            L.screen_fade_start = 0.0;
        } else {
            const float a = static_cast<float>(1.0 - (t < 0.0 ? 0.0 : t));
            draw_rectangle(0, 0, tex.screen_width, tex.screen_height, fade(Color::BLACK, a));
        }
    }

    if (next_screen.has_value()) {
        spdlog::info("Screen changed from {} to {} ({} textures)", L.current_screen, next_screen.value(),
                     live_texture_count());
        clear_input_buffers();
        if (tex.get_skin_config(SC::SCREEN_FADE_MS) && screen_fade_applies(L.current_screen, next_screen.value())) {
            L.screen_fade_start = g_frame_ms;
        } else {
            L.screen_fade_start = 0.0;
        }
        global_data.previous_screen = global_data.current_screen;
        L.current_screen = next_screen.value();
        global_data.current_screen = screens_to_string(L.current_screen);
        reset_input_lock();
    }

    if (!global_data.skinless) {
        draw_touch_drum(L.camera);

        if (global_data.config->general.fps_counter) {
            L.fps_counter.draw();
        }

        draw_skin_update_status();

        if (L.toast) {
            L.toast->draw();
        }

        debug_menu.draw();
    }
    ime_ui_draw(L.camera);

    draw_outer_border(tex.screen_width, tex.screen_height, L.last_color);

    end_blend_mode();
    end_mode_2d();
    {
        PROFILE_SCOPE_N("present");
        end_drawing();

        if (key_pressed(SDL_SCANCODE_F12)) {
            save_screenshot(L.current_screen); // before the swap, while the backends can still read this frame
        }
        if (!next_screen.has_value()) {
            swap_screen_buffer();
        }
    }

#if !defined(__EMSCRIPTEN__) && !defined(YATAIDON_PLATFORM_IOS)
    if (L.target_duration.count() > 0 && !platform_present_paces_frames()) {
        L.next_frame_time += L.target_duration;
        auto now = std::chrono::steady_clock::now();
        if (L.next_frame_time < now) {
            L.next_frame_time = now;
        }
        auto spin_start = L.next_frame_time - std::chrono::microseconds(500);
        if (spin_start > now) {
#ifdef _WIN32
            // the plain sleep overshoots by up to a 15.6 ms tick, which turned every other frame
            // into a ~17 ms one (frames came as ~1 ms / ~17 ms pairs at any target)
            if (!win32_precise_sleep_us(
                    std::chrono::duration_cast<std::chrono::microseconds>(spin_start - now).count()))
#endif
                std::this_thread::sleep_until(spin_start);
        }
        while (std::chrono::steady_clock::now() < L.next_frame_time) {
        }
    }
#endif
}

static int game_main(int argc, char* argv[]) {
    platform_configure_allocator();
    keep_early_log();
    spdlog::info("Starting YataiDON");
    std::error_code start_ec;
    const std::filesystem::path start_dir = std::filesystem::current_path(start_ec);
    set_working_directory_to_executable();
    const bool had_config = std::filesystem::exists("config.toml");
    global_data.config = new Config(get_config());
    const bool gen3 = global_data.config->general.score_method == ScoreMethod::GEN3;
    global_data.needs_onboarding = !had_config || !std::filesystem::exists(gen3 ? "scores_gen3.db" : "scores.db");

    save_config(*global_data.config);
    setup_logging(global_data.config->general.log_level);
    Screens initial_screen = check_args(argc, argv, start_dir);
    if (auto replay = platform_replay_file()) {
        global_data.replay_viewer = true;
        ReplayViewerScreen::load(*replay);
        initial_screen = Screens::GAME;
    }
    init_scores_manager(global_data.config->general.score_method == ScoreMethod::GEN3);
    unsigned int flags = platform_window_flags(0);
    if (global_data.config->video.vsync) {
        flags |= window_flag::VSYNC;
        spdlog::info("VSync enabled");
    }
#ifdef YATAIDON_PLATFORM_IOS
    ios_configure_window_flags(flags);
#endif
    set_window_flags(flags);
    set_renderer_preference(global_data.config->video.renderer.c_str());
    quiet_raylib_log();
    platform_init_window();
    try {
        load_skin();
    } catch (const std::exception& e) {
        spdlog::error("Starting without a skin: {}", e.what());
        global_data.skinless = true;
        global_data.needs_onboarding = true;
        initial_screen = Screens::ONBOARDING;
    }
    apply_queued_window_resize();

    // Apply config defaults for empty access codes
    if (global_data.config->network.access_code_1.empty()) {
        global_data.config->network.access_code_1 = "0";
    }
    if (global_data.config->network.access_code_2.empty()) {
        global_data.config->network.access_code_2 = "1";
    }

    scores_manager.player_1 = global_data.config->network.access_code_1;
    scores_manager.player_2 = global_data.config->network.access_code_2;
    if (auto pd = scores_manager.get_player_data(scores_manager.player_1)) {
        scores_manager.player_1_data = *pd;
    }
    if (auto pd = scores_manager.get_player_data(scores_manager.player_2)) {
        scores_manager.player_2_data = *pd;
    }

    if (global_data.config->general.auto_update) {
        game_updater.start_game();
    }
    if (global_data.config->general.skin_updater) {
        skin_updater.start();
    }

    platform_initialize_after_window();

    const int target_fps = global_data.config->video.target_fps =
        platform_apply_target_fps(global_data.config->video.target_fps);
    if (target_fps != -1) {
        spdlog::info("Target FPS set to {}", target_fps);
    }

    g_loop = new LoopState();
    LoopState& L = *g_loop;

    L.current_screen = initial_screen;
    global_data.current_screen = screens_to_string(initial_screen);
    L.target_duration = frame_duration(target_fps);

    populate_screens(L.screens);

    L.camera = compute_camera2d(tex.screen_width, tex.screen_height);

#if !defined(__EMSCRIPTEN__) && !defined(YATAIDON_PLATFORM_IOS)
    // Only one of them: with bgfx both are the same toggle, and the second would undo the first.
    if (global_data.config->video.fullscreen) {
        toggle_fullscreen();
        spdlog::info("Fullscreen enabled");
    } else if (global_data.config->video.borderless) {
        toggle_borderless_windowed();
        spdlog::info("Borderless window enabled");
    }
#endif

    set_separate_alpha_blend();
    disable_exit_key();
    hide_cursor();

    L.next_frame_time = std::chrono::steady_clock::now();
#ifdef __EMSCRIPTEN__
    return emscripten_run_main_loop(run_frame);
#elif defined(YATAIDON_PLATFORM_IOS)
    return ios_run_main_loop(run_frame);
#else
#ifdef YATAIDON_INPUT_THREAD
    input_thread = std::thread(input_polling_thread);
#endif
    start_midi_input(global_data.config->midi);

    while (!window_should_close()) {
        process_midi_events();

        // Consume buffered quit-key presses while editing to prevent a delayed game exit after the field closes.
        if (check_key_pressed(global_data.config->keys.exit_key) &&
            !is_text_input_key(global_data.config->keys.exit_key)) {
            break;
        }
        run_frame();
    }

    if (L.current_screen == Screens::SETTINGS) {
        SettingsScreen::save();
    }

    shutdown_midi_input();
    input_thread_running = false;
    if (input_thread.joinable()) {
        input_thread.join();
    }
    network.shutdown();
#ifdef YATAIDON_HAS_DISCORD
    discord_shutdown();
#endif
    skin_updater.shutdown();
    game_updater.shutdown();
#ifndef YATAIDON_INPUT_THREAD
    shutdown_sdl_joysticks();
#endif
    delete g_loop;
    g_loop = nullptr;
    get_song_library_loader().stop();
    navigator.stop_loading();
    stop_song_list_writing();
    scores_manager.finish_saves();
    // Cleanup needs a live SDL/OpenGL context and config.
    webcam.close();
    unload_skin();
    stop_text_building();
    GradientTextures::stop_preparing();
    delete global_data.config;
    global_data.config = nullptr;
    platform_close_window();
    spdlog::info("Game closed");
    stop_logging_thread();
#endif
    return 0;
}

int main(int argc, char* argv[]) {
    return platform_run_main(game_main, argc, argv);
}
