#include <3ds.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <exception>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <sys/iosupport.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../platform/3ds/audio/audio_ndsp.h"
#include "../../platform/3ds/audio/drum_sound.h"
#include "../../platform/3ds/audio/sound_files.h"
#include "../../platform/3ds/files/card_log.h"
#include "../../platform/3ds/files/card_rest.h"
#include "../../platform/3ds/files/datafs.h"
#include "../../platform/3ds/files/sqlite-vfs.h"
#include "../../platform/3ds/gfx/font_metrics.h"
#include "../../platform/3ds/gfx/gfx_citro3d.h"
#include "../../platform/3ds/input/drum_buttons.h"
#include "../../platform/3ds/input/keyboard.h"
#include "../../platform/3ds/network/http_client.h"
#include "../../platform/3ds/network/sockets.h"
#include "../../platform/3ds/skin/setup_screen.h"
#include "../../platform/3ds/skin/skin_image.h"
#include "../../platform/3ds/system/heap_count.h"
#include "../../platform/3ds/system/overlay.h"
#include "../../platform/3ds/system/threads.h"
#include "../libs/audio/audio.h"
#include "../libs/file/config.h"
#include "../libs/file/filesystem.h"
#include "../libs/gfx.h"
#include "../libs/gfx/sdl_compat.h"
#include "../libs/global_data.h"
#include "../libs/input/input.h"
#include "../libs/math/animation.h"
#include "../libs/network/network.h"
#include "../libs/network/online_songs.h"
#include "../libs/notify.h"
#include "../libs/profiler.h"
#include "platform.h"

extern "C" {
u32 __stacksize__ = 1024 * 1024;
// Linear memory holds every texture. A song's screen needs about 28 MB, a battle's 33 MB of pages next to 5.8 MB of
// poses; only blocks of some size can borrow from it (heap_count.c).
u32 __ctru_linear_heap_size = 44u << 20;
}

namespace {

    std::mutex log_mutex;
    std::string log_pending;

    void emit_log_line(const std::string& line) {
        svcOutputDebugString(line.c_str(), static_cast<s32>(line.size()));
        overlay::log_line(line);
    }

    ssize_t log_write(struct _reent*, void*, const char* text, size_t length) {
        std::scoped_lock lock(log_mutex);
        for (size_t i = 0; i < length; i++) {
            if (log_pending.empty() && text[i] != '\n') {
                const double elapsed = overlay::frame_elapsed_ms();
                if (elapsed >= 50.0 && elapsed < 60000.0) {
                    char stamp[24];
                    std::snprintf(stamp, sizeof(stamp), "[+%.0f ms] ", elapsed);
                    log_pending = stamp;
                }
            }
            if (text[i] == '\n') {
                emit_log_line(log_pending);
                log_pending.clear();
            } else if (text[i] != '\r') {
                log_pending.push_back(text[i]);
            }
        }
        return static_cast<ssize_t>(length);
    }

    const devoptab_t log_device = {
        .name = "log",
        .structSize = 0,
        .open_r = nullptr,
        .close_r = nullptr,
        .write_r = log_write,
    };

    void redirect_standard_output() {
        devoptab_list[STD_OUT] = &log_device;
        devoptab_list[STD_ERR] = &log_device;
        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
    }

    std::atomic<u64> paused_ticks{0};
    std::atomic<u64> pause_started{0};
    std::atomic<bool> suspended{false};
    std::atomic<bool> came_back{false};
    aptHookCookie apt_cookie;

    void apt_hook(APT_HookType type, void*) {
        switch (type) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP:
            if (!suspended.exchange(true)) {
                pause_started = svcGetSystemTick();
            }
            break;
        case APTHOOK_ONRESTORE:
        case APTHOOK_ONWAKEUP:
            if (suspended.exchange(false)) {
                came_back = true;
                paused_ticks += svcGetSystemTick() - pause_started.load();
            }
            break;
        default:
            break;
        }
    }

    void stop_touch_thread();

    [[noreturn]] void fatal(const char* what, const char* detail) {
        stop_touch_thread();
        gfx_citro3d::bottom_to_log_now();
        card_log::last_line("FATAL: %s: %s", what, detail);
        card_log::write_out();
        std::printf("FATAL: %s: %s\n", what, detail);
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) {
                break;
            }
            gspWaitForVBlank();
        }
        std::_Exit(1);
    }

} // namespace

std::filesystem::path platform_get_working_directory() {
    return datafs::ROOT;
}

void platform_install_crash_handlers() {}

namespace {
    bool rescan_songs = false;

    bool set_up();
} // namespace

namespace {
    constexpr const char* LAST_LINE = "the game ends, ";

    void repeat_last_words() {
        std::FILE* const file = std::fopen("sdmc:/3ds/YataiDON/latest.log", "r");
        if (!file) {
            return;
        }
        char text[2048];
        std::fseek(file, 0, SEEK_END);
        std::fseek(file, std::max(0L, std::ftell(file) - static_cast<long>(sizeof(text))), SEEK_SET);
        std::string_view rest(text, std::fread(text, 1, sizeof(text), file));
        std::fclose(file);
        if (rest.contains(LAST_LINE)) {
            return;
        }
        card_log::line("the last session was not closed: a crash, a pulled battery or the power button");
        while (!rest.empty()) {
            const std::string_view words = rest.substr(0, rest.find('\n'));
            rest.remove_prefix(std::min(rest.size(), words.size() + 1));
            if ((words.contains("FATAL") || words.contains("[critical]")) && !words.contains("last session")) {
                card_log::line("in the last session: %.*s", static_cast<int>(words.size()), words.data());
            }
        }
    }
} // namespace

namespace {
    void say_what_runs_where() {
        const char* model = "unknown";
        if (R_SUCCEEDED(cfguInit())) {
            static constexpr const char* MODELS[] = {"3DS", "3DS XL", "New 3DS", "2DS", "New 3DS XL", "New 2DS XL"};
            u8 number = 0xFF;
            if (R_SUCCEEDED(CFGU_GetSystemModel(&number)) && number < std::size(MODELS)) {
                model = MODELS[number];
            }
            cfguExit();
        }
        card_log::line("%s git %s built %s", YATAIDON_BUILD_LABEL, YATAIDON_GIT_HASH, YATAIDON_BUILD_DATE);
        card_log::line("%s; free: %.1f MB of %.1f MB, linear %.1f MB of %.1f MB", model,
                       static_cast<double>(envGetHeapSize() - yataidon_3ds_heap_in_use()) / 1048576.0,
                       static_cast<double>(envGetHeapSize()) / 1048576.0,
                       static_cast<double>(linearSpaceFree()) / 1048576.0,
                       static_cast<double>(envGetLinearHeapSize()) / 1048576.0);
    }

    void write_last_of_log() {
        const u64 seen = gfx_citro3d::close_seen();
        card_log::last_line("%s%d ms after it was asked to", LAST_LINE,
                            seen != 0 ? static_cast<int>((svcGetSystemTick() - seen) / (SYSCLOCK_ARM11 / 1000)) : 0);
        card_log::write_out();
    }
} // namespace

namespace {
    // Black until the game's first frame: the screen's memory holds whatever was in it.
    void clear_top_screen() {
        for (int buffer = 0; buffer < 2; buffer++) {
            u16 width = 0, height = 0;
            u8* const pixels = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &width, &height);
            std::memset(pixels, 0, static_cast<size_t>(width) * height * 3);
            gfxFlushBuffers();
            gfxSwapBuffers();
            gspWaitForVBlank();
        }
    }
} // namespace

namespace {
    bool song_list_ahead = true;
    std::string skin_url;
    bool first_start = false;

    void read_port_settings() {
        const std::string path = (platform_get_working_directory() / "config.toml").string();
        std::error_code error;
        if (!std::filesystem::exists(path, error)) {
            first_start = true;
            return;
        }
        try {
            const toml::table file = toml::parse_file(path);
            song_list_ahead = file["3ds"]["song_list_ahead"].value_or(true);
            skin_url = file["3ds"]["skin_url"].value_or(std::string());
            gfx_citro3d::set_song_list_ahead(song_list_ahead);
        } catch (const std::exception&) { // the game reads the file again, and reports what is wrong with it
            return;
        }
    }
} // namespace

namespace {
    // SQLite's words do not say which file it is. It need not be damaged (a card that did not answer ends here too), so
    // the player is not told to delete it before there is a copy.
    std::string explained(const std::string& error) {
        if (!error.starts_with("Failed to open database") && !error.starts_with("Failed to read database")) {
            return error;
        }
        const bool gen3 =
            global_data.config != nullptr && global_data.config->general.score_method == ScoreMethod::GEN3;
        return error + "\nThe scores in sdmc:/3ds/YataiDON/" + (gen3 ? "scores_gen3.db" : "scores.db") +
               " could not be read.\nPress START and start the game again. If this comes back, copy that file to a "
               "computer to keep it, then take it off the card: the game starts with empty scores.";
    }
} // namespace

int platform_run_main(int (*game_main)(int, char**), int, char**) {
    // A title started from the Home Menu has no arguments, which the game reads as a malformed command line.
    static char name[] = "YataiDON";
    static char* arguments[] = {name, nullptr};
    osSetSpeedupEnable(true);
    // Without this time limit, threads on core 1 never run. It comes before anything that starts one there.
    APT_SetAppCpuTimeLimit(30);
    hidScanInput();
    rescan_songs = (hidKeysHeld() & (KEY_L | KEY_R)) != 0;
    gfxInitDefault();
    clear_top_screen();
    overlay::init();
    redirect_standard_output();
    aptHook(&apt_cookie, apt_hook, nullptr);
    if (R_FAILED(romfsInit())) {
        fatal("RomFS", "could not be mounted");
    }
    if (!datafs::mount()) {
        fatal("SD card", "the data folder sdmc:/3ds/YataiDON could not be created");
    }
    read_port_settings();
    std::printf("%s git %s built %s\n", YATAIDON_BUILD_LABEL, YATAIDON_GIT_HASH, YATAIDON_BUILD_DATE);
    say_what_runs_where();
    yataidon_3ds_report_threads();
    repeat_last_words();
    if (yataidon_3ds_sqlite_initialize() != 0) {
        fatal("SQLite", "the file layer could not be set up");
    }

    int result = 1;
    try {
        result = set_up() ? game_main(1, arguments) : 0;
    } catch (const std::exception& error) {
        fatal("exception", explained(error.what()).c_str());
    } catch (...) {
        fatal("exception", "unknown type");
    }
    stop_touch_thread();
    std::printf("game_main returned %d\n", result);
    write_last_of_log();
    yataidon_3ds_end_system_threads(); // here already, so that the log can say how it went
    for (int waited = 0; sockets::in_match() && waited < 300; waited++) {
        svcSleepThread(10'000'000LL);
    }
    http_client::stop();
    skin_image::unmount();
    romfsExit();
    aptUnhook(&apt_cookie);
    gfxExit();
    return result;
}

void platform_init_window() {
    // SDL's built-in layout for this console goes by position (B confirms). This one goes by label, as the
    // Switch port does (A confirms, B goes back), except that START is the global back, which pauses a song, and
    // SELECT restarts one.
    SDL_SetHint(
        SDL_HINT_GAMECONTROLLERCONFIG,
        "000000004e696e74656e646f20334400,Nintendo 3DS,crc:3210,a:b0,b:b1,x:b11,y:b10,touchpad:b3,start:b2,"
        "dpright:b4,dpleft:b5,dpup:b6,dpdown:b7,rightshoulder:b8,leftshoulder:b9,lefttrigger:b14,"
        "righttrigger:b15,leftstick:b16,rightstick:b17,back:b18,guide:b19,leftx:a0,lefty:a1,rightx:a2,righty:a3,");
    // By default SDL looks a pad up in a locked table for each button, a system call each time. "1" leaves the checks
    // for null.
    SDL_SetHint(SDL_HINT_INVALID_PARAM_CHECKS, "1");
    init_window(400, 240, "YataiDON");
}

void platform_close_window() {
    close_window();
}

namespace {
    void* main_thread_tls = nullptr;
} // namespace

void platform_initialize_after_window() {
    // An exception that leaves a thread goes straight back to the Home Menu without a word: log it first.
    main_thread_tls = getThreadLocalStorage();
    std::set_terminate([] {
        char what[160] = "no exception (std::terminate called)";
        if (const std::exception_ptr current = std::current_exception()) {
            try {
                std::rethrow_exception(current);
            } catch (const std::exception& e) {
                std::snprintf(what, sizeof(what), "%s", e.what());
            } catch (...) {
                std::snprintf(what, sizeof(what), "not a std::exception");
            }
        }
        card_log::last_line("FATAL: uncaught exception: %s", what);
        card_log::write_out();
        std::printf("FATAL: uncaught exception on a thread: %s (exceptions in flight %d, %s thread, %d thread starts "
                    "failed so far)\n",
                    what, std::uncaught_exceptions(), getThreadLocalStorage() == main_thread_tls ? "main" : "another",
                    yataidon_3ds_threads_failed());
        std::abort();
    });
    if (!global_data.skinless) {
        global_data.needs_onboarding = false;
    }
}

void platform_initialize_animation_worker() {}

extern "C" {
u32 __real_hidKeysDown(void);
u32 __real_hidKeysUp(void);
}

// Merged into what the HID service reports, so such a press takes the path of any other. Let go in the next frame.
namespace {
    u32 tapped_down = 0;
    u32 tapped_up = 0;
    u32 tapped_held = 0;

    constexpr int BOTTOM_WIDTH = 320, BOTTOM_HEIGHT = 240;
    // Read every millisecond from the HID service's shared memory: fast taps come and go between two frames. At most
    // one new hit a frame goes to the game. Offsets as in libctru's hidScanInput: newest index at 0xB8, eight entries
    // of {u16 x, u16 y, u32 pressed} from 0xC8.
    struct TouchChange {
        bool down;
        u16 x, y;
        s8 sounded;
    };
    constexpr s8 NO_VOICE = DrumButtons::NO_VOICE;
    struct LiveDrum {
        DrumButtons::Voices key;
        s8 touch_don, touch_ka;
    };
    constexpr LiveDrum SILENT_DRUM = [] {
        LiveDrum drum{};
        drum.key = DrumButtons::silent();
        drum.touch_don = drum.touch_ka = NO_VOICE;
        return drum;
    }();
    LiveDrum live_drum = SILENT_DRUM; // what a press sounds now; under touch_lock
    LiveDrum next_drum = SILENT_DRUM; // named by the game in this frame; main thread
    constexpr u64 TICKS_PER_MS = SYSCLOCK_ARM11 / 1000;
    // Under touch_lock. 4 ms open before a button counts again.
    DrumButtons drum_buttons(4 * TICKS_PER_MS, 40 * TICKS_PER_MS);
    int sounds_started[drum_sound::VOICES] = {}; // for presses the game gets in this frame; main thread

    LightLock touch_lock = 1;    // open, as LightLock_Init leaves it
    TouchChange touch_queue[64]; // under touch_lock
    unsigned touch_queued = 0;
    std::atomic<bool> touch_thread_running{false};

    bool touch_was_down = false;

    void sample_touch() {
        const volatile u32* shared = hidSharedMem;
        if (shared == nullptr) {
            return;
        }
        const u32 newest = shared[0xB8 / 4];
        const u32 index = newest > 7 ? 7 : newest;
        const u32 position = shared[(0xC8 + index * 8) / 4];
        const bool down = shared[(0xCC + index * 8) / 4] != 0;
        if (down == touch_was_down) {
            return;
        }
        touch_was_down = down;
        const auto x = static_cast<u16>(position & 0xFFFF), y = static_cast<u16>(position >> 16);
        LightLock_Lock(&touch_lock);
        if (touch_queued < std::size(touch_queue)) {
            s8 sounded = NO_VOICE;
            if (down && live_drum.touch_don != NO_VOICE) {
                const std::optional<bool> don = second_screen_touch_is_don(x, y, BOTTOM_WIDTH, BOTTOM_HEIGHT);
                const s8 voice = !don ? NO_VOICE : *don ? live_drum.touch_don : live_drum.touch_ka;
                sounded = voice != NO_VOICE && drum_sound::play(voice) ? voice : NO_VOICE;
            }
            touch_queue[touch_queued++] = {down, x, y, sounded};
        }
        LightLock_Unlock(&touch_lock);
    }

    std::atomic<bool> circle_pad_is_don{false};
    bool drum_played = false; // in the frame before; main thread
    u32 with_circle_pad(u32 keys);

    // The buttons' own register (HID_PAD), 0 for pressed; the HID service copies it only every 4 ms. app.rsf asks for
    // this page. Null where it was not granted.
    const volatile u16* pad_register() {
        static const volatile u16* const at = [] {
            constexpr u32 ADDRESS = 0x1EC46000;
            MemInfo memory{};
            PageInfo page{};
            const bool readable = R_SUCCEEDED(svcQueryMemory(&memory, &page, ADDRESS)) &&
                                  memory.state != MEMSTATE_FREE && (memory.perm & MEMPERM_READ) != 0;
            std::printf("drum: buttons from %s\n", readable ? "their register" : "the HID service");
            return readable ? reinterpret_cast<const volatile u16*>(ADDRESS) : nullptr;
        }();
        return at;
    }

    void sound_presses(u32 held) {
        const u64 now = svcGetSystemTick();
        drum_buttons.service_shows(held, now, live_drum.key, [](s8 voice) { return drum_sound::play(voice); });
    }

    // ZL and ZR come from ir:rst. Offsets as libctru's scans use them.
    void sample_buttons() {
        const volatile u32* pad = hidSharedMem;
        if (pad == nullptr) {
            return;
        }
        const auto newest = [](const volatile u32* section) {
            const u32 index = section[4];
            return index > 7 ? 7 : index;
        };
        u32 held = pad[10 + newest(pad) * 4];
        if (const volatile u32* more = irrstSharedMem) {
            held |= more[6 + newest(more) * 4];
        }
        LightLock_Lock(&touch_lock);
        if (const volatile u16* pad_now = pad_register()) {
            // After the service's copy, so that this is the newer of the two.
            const u32 down = DrumButtons::without_opposites(~static_cast<u32>(*pad_now) & 0xFFF);
            const u64 now = svcGetSystemTick();
            drum_buttons.register_shows(down, now, live_drum.key, [](s8 voice) { return drum_sound::play(voice); });
        }
        sound_presses(with_circle_pad(held));
        LightLock_Unlock(&touch_lock);
    }

    // Stopped and waited for before the game returns: libctru's exit unmaps the HID shared memory, and a read
    // after that is a data abort when the game is closed from the Home Menu.
    std::atomic<bool> touch_thread_stop{false};
    Thread touch_thread = nullptr;

    void touch_thread_main(void*) {
        while (!touch_thread_stop.load(std::memory_order_relaxed)) {
            sample_touch();
            sample_buttons();
            svcSleepThread(500'000);
        }
    }

    bool touch_thread_tried = false;
    void start_touch_thread() {
        touch_thread_tried = true;
        pad_register();
        touch_thread = threadCreate(touch_thread_main, nullptr, 4 * 1024, 0x18, 3, false);
        if (touch_thread == nullptr) {
            touch_thread = threadCreate(touch_thread_main, nullptr, 4 * 1024, 0x18, -2, false);
        }
        touch_thread_running = touch_thread != nullptr;
        if (!touch_thread_running) {
            std::printf("touch: no thread for the panel; read once a frame\n");
        }
    }

    void stop_touch_thread() {
        if (touch_thread == nullptr) {
            return;
        }
        touch_thread_stop = true;
        threadJoin(touch_thread, U64_MAX);
        threadFree(touch_thread);
        touch_thread = nullptr;
        touch_thread_running = false;
    }

    u32 taps_between_scans() {
        if (!touch_thread_running.load(std::memory_order_relaxed)) {
            return 0;
        }
        sample_buttons();
        const u32 seen = with_circle_pad(hidKeysHeld() | __real_hidKeysDown());
        LightLock_Lock(&touch_lock);
        const u32 missed = drum_buttons.pressed & ~drum_buttons.held & ~seen;
        drum_buttons.pressed &= drum_buttons.held & ~with_circle_pad(hidKeysHeld() & ~__real_hidKeysDown());
        drum_buttons.pressed |= missed;
        LightLock_Unlock(&touch_lock);
        return missed;
    }

    void begin_drum_frame(u32 down) {
        std::ranges::fill(sounds_started, 0);
        LightLock_Lock(&touch_lock);
        sound_presses(drum_buttons.held);
        for (unsigned bit = 0; bit < 32; bit++) {
            if ((down & BIT(bit)) != 0 && drum_buttons.sounded[bit] != NO_VOICE) {
                sounds_started[drum_buttons.sounded[bit]]++;
                drum_buttons.sounded[bit] = NO_VOICE;
            }
        }
        drum_buttons.pressed &= ~down;
        // While a transition locks input (0.7 s at the start of every song) the game takes no press, and one still held
        // when the lock ends counts then. It sounds there, so it must not have sounded before.
        live_drum = is_input_locked() ? SILENT_DRUM : next_drum;
        LightLock_Unlock(&touch_lock);
        next_drum = SILENT_DRUM;
    }

    bool touch_down = false;
    int touch_id = 0;
    TouchChange last_touch{};

    bool deliver_touches(bool to_drum) {
        LightLock_Lock(&touch_lock);
        unsigned used = 0;
        bool pressed = false;
        for (; used < touch_queued; used++) {
            const TouchChange& change = touch_queue[used];
            if (change.down) {
                if (pressed) {
                    break;
                }
                pressed = true;
                if (to_drum && change.sounded != NO_VOICE) {
                    sounds_started[change.sounded]++;
                }
                if (touch_down) {
                    push_second_screen_touch(false, touch_id, last_touch.x, last_touch.y, BOTTOM_WIDTH, BOTTOM_HEIGHT);
                }
                touch_id ^= 1;
                last_touch = change;
                touch_down = to_drum;
                if (to_drum) {
                    push_second_screen_touch(true, touch_id, change.x, change.y, BOTTOM_WIDTH, BOTTOM_HEIGHT);
                }
            } else {
                if (pressed) {
                    break;
                }
                if (touch_down) {
                    push_second_screen_touch(false, touch_id, last_touch.x, last_touch.y, BOTTOM_WIDTH, BOTTOM_HEIGHT);
                    touch_down = false;
                }
            }
        }
        std::copy(touch_queue + used, touch_queue + touch_queued, touch_queue);
        touch_queued -= used;
        const bool more = touch_queued > 0;
        LightLock_Unlock(&touch_lock);
        if (!to_drum && touch_down) {
            push_second_screen_touch(false, touch_id, last_touch.x, last_touch.y, BOTTOM_WIDTH, BOTTOM_HEIGHT);
            touch_down = false;
        }
        return more;
    }

    // Drops the taps and presses meant for the console's keyboard or the Home Menu.
    void forget_input() {
        LightLock_Lock(&touch_lock);
        touch_queued = 0;
        drum_buttons.pressed = 0;
        drum_buttons.sounded = DrumButtons::silent();
        LightLock_Unlock(&touch_lock);
        if (touch_down) {
            push_second_screen_touch(false, touch_id, last_touch.x, last_touch.y, BOTTOM_WIDTH, BOTTOM_HEIGHT);
            touch_down = false;
        }
    }

    // ZL+ZR+START+SELECT swaps the bottom screen between the drum and the log. While ZL and ZR are held the game does
    // not see START or SELECT.
    constexpr u32 COMBO = KEY_ZL | KEY_ZR | KEY_START | KEY_SELECT;
    bool combo_guard() {
        return ((hidKeysHeld() | tapped_held) & (KEY_ZL | KEY_ZR)) == (KEY_ZL | KEY_ZR);
    }
    void look_for_combo() {
        const u32 down = __real_hidKeysDown() | tapped_down;
        if (((hidKeysHeld() | tapped_held) & COMBO) == COMBO && (down & COMBO) != 0) {
            overlay::toggle_bottom();
        }
    }

} // namespace

namespace {
    // In a song each direction of the Circle Pad is a don of its own, on four key bits the console does not use.
    // Elsewhere it does what the D-pad does.
    constexpr struct {
        u32 pad, dpad, don;
    } CIRCLE_PAD[] = {{KEY_CPAD_UP, KEY_DUP, BIT(16)},
                      {KEY_CPAD_DOWN, KEY_DDOWN, BIT(17)},
                      {KEY_CPAD_LEFT, KEY_DLEFT, BIT(18)},
                      {KEY_CPAD_RIGHT, KEY_DRIGHT, BIT(19)}};

    u32 with_circle_pad(u32 keys) {
        const bool don = circle_pad_is_don.load(std::memory_order_relaxed);
        for (const auto& direction : CIRCLE_PAD) {
            if (keys & direction.pad) {
                keys |= don ? direction.don : direction.dpad;
            }
        }
        return keys;
    }

    void set_circle_pad(bool don) {
        LightLock_Lock(&touch_lock);
        if (circle_pad_is_don.exchange(don) != don) {
            drum_buttons.held = with_circle_pad(drum_buttons.held);
        }
        LightLock_Unlock(&touch_lock);
    }

    // Released as both: the pad may have been pushed as the one and be let go as the other.
    u32 circle_pad_released(u32 keys) {
        for (const auto& direction : CIRCLE_PAD) {
            if (keys & direction.pad) {
                keys |= direction.don | (direction.dpad & ~hidKeysHeld());
            }
        }
        return keys;
    }

    // ZL+ZR in song select toggles a favourite. Each trigger alone turns the wheel, so the first one waits a moment for
    // the other.
    constexpr u32 TRIGGERS = KEY_ZL | KEY_ZR;
    constexpr u64 TRIGGER_WAIT_TICKS = SYSCLOCK_ARM11 / 1000 * 60;
    constexpr u64 TRIGGER_HOLD_TICKS = SYSCLOCK_ARM11 / 1000 * 200;
    struct Triggers {
        u32 down = 0, up = 0;
        u32 waiting = 0;
        u32 late_up = 0;
        u32 told = 0;
        u64 since = 0;
        enum : u8 {
            APART,
            TOGETHER,
            DONE
        } state = APART;
    } triggers;

    bool selecting_song() {
        return std::ranges::contains(
            std::array{"SONG_SELECT", "PRACTICE_SELECT", "AI_SELECT", "BATTLE_SELECT", "ONLINE_SELECT"},
            std::string_view(global_data.current_screen));
    }

    void read_triggers() {
        const u32 down = (__real_hidKeysDown() | tapped_down) & TRIGGERS;
        const u32 up = (__real_hidKeysUp() | tapped_up) & TRIGGERS;
        const u32 keys_held = hidKeysHeld() | tapped_held;
        const u64 now = svcGetSystemTick();
        const bool selecting = selecting_song();
        Triggers& t = triggers;
        t.down = 0;
        t.up = std::exchange(t.late_up, 0);
        if (down != 0 && t.waiting == 0) {
            t.since = now;
        }
        t.up |= t.told & down;
        t.told &= ~down;
        t.waiting |= down;
        if (t.state == Triggers::APART && selecting && t.waiting == TRIGGERS) {
            t.state = Triggers::TOGETHER;
            t.since = now;
        }
        if (t.state != Triggers::APART && !selecting) {
            t.state = Triggers::APART;
            t.waiting = down;
        }
        if (t.state != Triggers::APART) {
            if ((keys_held & (KEY_START | KEY_SELECT)) != 0) {
                t.state = Triggers::DONE;
            } else if (t.state == Triggers::TOGETHER && (up != 0 || now - t.since >= TRIGGER_HOLD_TICKS)) {
                t.state = Triggers::DONE;
                keyboard::press_space();
            }
            if ((keys_held & TRIGGERS) == 0) {
                t.state = Triggers::APART;
                t.waiting = 0;
            }
            return;
        }
        const u32 gone = t.waiting & up & ~down;
        if (t.waiting != 0 && (!selecting || gone != 0 || now - t.since >= TRIGGER_WAIT_TICKS)) {
            t.down = std::exchange(t.waiting, 0);
            t.told |= t.down;
        }
        const u32 let_go = t.told & ~keys_held & ~t.up;
        t.late_up = let_go & t.down;
        t.up |= let_go & ~t.down;
        t.told &= ~let_go;
    }

    void forget_waiting_triggers() {
        triggers.told |= std::exchange(triggers.waiting, 0);
    }

    void skip_songs() {
        if (triggers.down != 0 && selecting_song() && global_data.config &&
            global_data.config->keys.gamepad_menu_layout) {
            keyboard::press_ctrl((triggers.down & KEY_ZR) != 0);
        }
    }
} // namespace

extern "C" {
u32 __wrap_hidKeysDown(void) {
    const u32 keys = with_circle_pad(((__real_hidKeysDown() | tapped_down) & ~TRIGGERS) | triggers.down);
    return combo_guard() ? keys & ~(KEY_START | KEY_SELECT) : keys;
}
u32 __wrap_hidKeysUp(void) {
    return circle_pad_released(((__real_hidKeysUp() | tapped_up) & ~TRIGGERS) | triggers.up);
}
}

bool platform_hold_background_writes() {
    return !card_rest::for_long();
}

bool platform_hold_background_work() {
    return card_rest::browsing_or_loading();
}

namespace {
    void make_pad_drums();
}

void platform_poll_input() {
    card_rest::frame((hidKeysHeld() | tapped_held) != 0);
    // SDL's joystick driver for this console reads the pressed and released sets but leaves the scan to SDL's
    // video driver, which this port does not have.
    make_pad_drums();
    set_circle_pad(std::exchange(drum_played, false));
    hidScanInput();
    if (came_back.exchange(false) | keyboard::take_shown()) {
        forget_input();
    }
    tapped_up = tapped_held;
    tapped_down = tapped_held = taps_between_scans();

    keyboard::poll();
    read_triggers();
    skip_songs();
    look_for_combo();
    if (!touch_thread_tried) {
        start_touch_thread();
    }
    if (!touch_thread_running.load(std::memory_order_relaxed)) {
        sample_touch();
    }
    begin_drum_frame(with_circle_pad(__real_hidKeysDown() | tapped_down));
    deliver_touches(gfx_citro3d::bottom_is_drum());
}

namespace {
    std::optional<setup_screen::Choices> first_choices;

    unsigned buttons_before_the_game() {
        hidScanInput();
        return __real_hidKeysDown();
    }

    bool set_up() {
        setup_screen::Outcome outcome =
            setup_screen::run({.first_start = first_start, .skin_url = skin_url, .buttons = buttons_before_the_game});
        first_choices = std::move(outcome.choices);
        clear_top_screen();
        return outcome.play;
    }
} // namespace

// The buttons and the panel go through the same hands as in a frame, down to SDL and the game's own list of what is
// held. Forgetting them here alone would make a button held since the load a new press at the next scan.
void platform_collect_input() {
    hidScanInput();
    tapped_down = tapped_up = 0;
    read_triggers();
    forget_waiting_triggers();
    look_for_combo();
    if (touch_thread_running.load(std::memory_order_relaxed)) {
        sample_buttons(); // after the scan, so that what it has and the scan has not is a press the next scan brings
    } else {
        sample_touch();
    }
    SDL_UpdateGamepads();
    poll_keyboard_once();
    LightLock_Lock(&touch_lock);
    const u32 to_come = drum_buttons.held & ~with_circle_pad(hidKeysHeld());
    drum_buttons.pressed &= to_come;
    for (unsigned bit = 0; bit < 32; bit++) {
        if ((to_come & BIT(bit)) == 0) {
            drum_buttons.sounded[bit] = NO_VOICE;
        }
    }
    LightLock_Unlock(&touch_lock);
    while (deliver_touches(gfx_citro3d::bottom_is_drum())) {
    }
    std::ranges::fill(sounds_started, 0);
}

namespace {
    bool drum_audible[drum_sound::VOICES] = {};

    int ready_voices(PlayerNum sound_player, const std::string& don, const std::string& kat) {
        if (sound_player != PlayerNum::P1 && sound_player != PlayerNum::P2) {
            return -1;
        }
        const int first = sound_player == PlayerNum::P1 ? 0 : 2;
        static u64 live_until[2] = {};
        u64& until = live_until[first / 2];
        const u64 now = svcGetSystemTick();
        if (now > until) {
            PROFILE_SCOPE_N("drum sounds");
            for (const bool is_don : {true, false}) {
                const int voice = first + (is_don ? 0 : 1);
                // 300 to 450 kB in one piece, which the heap may not have: the mixer plays the drum then.
                static RenderedSound rendered[drum_sound::VOICES];
                if (!drum_sound::has_sound(voice)) {
                    rendered[voice] = {};
                }
                const RenderedSound before = rendered[voice];
                float* stereo = nullptr;
                size_t samples = 0;
                drum_audible[voice] = audio.render_player_sound(
                    is_don ? don : kat, sound_player, VolumePreset::HITSOUND, rendered[voice], [&](size_t frames) {
                        samples = frames * 2;
                        stereo = static_cast<float*>(linearAlloc(samples * sizeof(float)));
                        return stereo;
                    });
                if (!drum_audible[voice]) {
                    rendered[voice] = {};
                } else if (rendered[voice] == before) {
                    continue;
                }
                drum_sound::set(voice, {stereo, drum_audible[voice] ? samples : 0});
                linearFree(stereo);
            }
        }
        until = now + SYSCLOCK_ARM11 / 4;
        return first;
    }
} // namespace

void platform_drum_live(PlayerNum input_player, PlayerNum sound_player, const std::string& don,
                        const std::string& kat) {
    static constexpr std::pair<unsigned, int> BUTTONS[] = {
        {0, 7}, {1, 6},  {2, 15}, {3, 18},  {4, 2},   {5, 4},   {6, 1},   {7, 3},   {8, 11},
        {9, 9}, {10, 5}, {11, 8}, {14, 10}, {15, 12}, {16, 16}, {17, 17}, {18, 13}, {19, 14},
    };
    drum_played = true;
    const int first = ready_voices(sound_player, don, kat);
    if (first < 0) {
        return;
    }
    const s8 don_voice = drum_audible[first] ? static_cast<s8>(first) : NO_VOICE;
    const s8 ka_voice = drum_audible[first + 1] ? static_cast<s8>(first + 1) : NO_VOICE;
    for (const auto& [bit, button] : BUTTONS) {
        if (next_drum.key[bit] == NO_VOICE) {
            if (const std::optional<bool> is_don = gamepad_button_is_don(input_player, button)) {
                next_drum.key[bit] = *is_don ? don_voice : ka_voice;
            }
        }
    }
    if (input_player != PlayerNum::P2) {
        next_drum.touch_don = don_voice;
        next_drum.touch_ka = ka_voice;
    }
}

void platform_drum_ready(PlayerNum sound_player, const std::string& don, const std::string& kat) {
    ready_voices(sound_player, don, kat);
}

bool platform_drum_hit(PlayerNum sound_player, bool don) {
    if (sound_player != PlayerNum::P1 && sound_player != PlayerNum::P2) {
        return false;
    }
    const int voice = (sound_player == PlayerNum::P1 ? 0 : 2) + (don ? 0 : 1);
    return drum_audible[voice] && drum_sound::play(voice);
}

double platform_song_lag_ms() {
    // The caller counts in the song's time, of which a slowed song plays less while it waits for the DSP.
    return audio_ndsp::song_lag_ms() * audio.get_sound_pitch("song");
}

bool platform_drum_sound_started(PlayerNum sound_player, bool don) {
    if (sound_player != PlayerNum::P1 && sound_player != PlayerNum::P2) {
        return false;
    }
    int& started = sounds_started[(sound_player == PlayerNum::P1 ? 0 : 2) + (don ? 0 : 1)];
    if (started == 0) {
        return false;
    }
    started--;
    return true;
}

unsigned platform_window_flags(unsigned flags) {
    return (flags & ~window_flag::RESIZABLE) | window_flag::VSYNC;
}

float platform_supersample() {
    return 2.0f;
}

int platform_apply_target_fps(int) {
    return 60;
}

bool platform_present_paces_frames() {
    return true;
}

bool platform_always_vsynced() {
    return true;
}

const PlatformTraits& platform_traits() {
    static constexpr PlatformTraits traits{
        .image_prefetch_budget = size_t{8} << 20,
        .label_budget = size_t{9} << 20,
        .most_match_boxes = 900,
        .background_interval = 2,
        .sound_stream_seconds = sound_files::STREAM_SECONDS,
        .new_songs_hint = "New songs found: hold L at the start to add them to search",
        .folder_picture_budget = size_t{24} << 20,
        .song_preview_images = false,
        .textures_off_main_thread = true,
        .keeps_online_charts_together = true,
        .only_game_removes_songs = true,
        .measure_loudness_ahead = false,
        .save_scores_in_background = true,
        .unpacks_whole_beatmaps = false,
        .borrow_animation_poses = true,
        .drum_only_on_second_screen = true,
        .reuses_lua_textures = true,
    };
    return traits;
}

TextureUploadBudget platform_texture_upload_budget() {
    return {256 * 1024, 1u << 20, false};
}

bool platform_threaded_renderer() {
    return false;
}

double platform_game_time_ms() {
    const u64 now = suspended.load() ? pause_started.load() : svcGetSystemTick();
    return static_cast<double>(now - paused_ticks.load()) * 1000.0 / SYSCLOCK_ARM11;
}

bool platform_is_suspended() {
    return suspended.load(std::memory_order_relaxed);
}

PlatformAudioDevice* platform_open_audio(PlatformMixCallback mix, void* context, double& sample_rate,
                                         unsigned long& frames) {
    return audio_ndsp::open(mix, context, sample_rate, frames, suspended);
}

void platform_close_audio(PlatformAudioDevice* device) {
    audio_ndsp::close(device);
}

std::unique_ptr<PlatformVideoDecoder> platform_open_video_decoder(const std::filesystem::path&,
                                                                  const std::atomic<bool>&) {
    return nullptr;
}

bool platform_take_text_replacement() {
    return keyboard::take_replacement();
}

bool platform_async_text_build() {
    return true;
}

Texture platform_load_folder_picture(const std::filesystem::path& file) {
    const Image image = load_image(file.string().c_str());
    const Texture texture = gfx_citro3d::load_within(image, 256);
    unload_image(image);
    return texture;
}

float platform_text_raster_scale() {
    return gfx_citro3d::text_scale();
}

Texture platform_load_text_texture(const Image& image, float raster_scale) {
    return gfx_citro3d::load_prescaled(image, raster_scale);
}

void platform_adjust_label_font(Font& font, std::span<const unsigned char> ttf, float layout_font_size,
                                float layout_spacing) {
    font_metrics::fit_advances(font, ttf, layout_font_size, layout_spacing, gfx_citro3d::text_scale());
}

bool platform_file_stamp(const std::filesystem::path&, int64_t&, int64_t&) {
    return false;
}

namespace {
    std::atomic<unsigned> folders_listed{0};
    std::atomic<u64> folder_named_at{0};
} // namespace

void platform_begin_file_scan() {
    folders_listed = 0;
    folder_named_at = svcGetSystemTick();
}

// The portable walk checks every part of every path on the card (fs::canonical), which takes minutes with a big pack.
// The card has no links to guard against.
bool platform_list_directory(const std::filesystem::path& path, std::vector<PlatformFileEntry>& entries) {
    const unsigned count = ++folders_listed;
    const u64 now = svcGetSystemTick();
    u64 named = folder_named_at;
    if (now - named >= 5ULL * SYSCLOCK_ARM11 && folder_named_at.compare_exchange_strong(named, now)) {
        spdlog::info("Song folders: {} listed, now in {}", count - 1, path.string());
        notify("Reading your songs: " + std::to_string(count - 1) + " folders so far");
    }
    DIR* directory = opendir(path.string().c_str());
    if (directory == nullptr) {
        return false;
    }
    std::vector<PlatformFileEntry> listed;
    while (const dirent* entry = readdir(directory)) {
        const std::string_view name = entry->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        listed.push_back({path / entry->d_name, entry->d_type == DT_DIR, 0});
    }
    closedir(directory);
    entries.insert(entries.end(), std::make_move_iterator(listed.begin()), std::make_move_iterator(listed.end()));
    return true;
}

bool platform_read_file(const char* path, std::vector<unsigned char>& out) {
    return online_songs::read_listed_chart(path, out);
}

bool platform_sync_file(const std::filesystem::path&) {
    return true;
}

bool platform_resolve_file_path(const std::filesystem::path& path, std::filesystem::path& resolved) {
    // Neither the SD card nor the title's own files have links, and std::filesystem cannot canonicalize a device
    // path (it takes "data:" for a relative folder name), so the tidied path is the answer.
    const bool has_device = path.native().find(':') != std::string::npos;
    resolved = (has_device ? path : fs::path(datafs::ROOT) / path).lexically_normal();
    return true;
}

bool platform_offers_setting(std::string_view path, std::string_view value) {
    static constexpr std::string_view LEFT_OUT[] = {
        "video/vsync",        "video/fullscreen",        "video/borderless",    "video/renderer",
        "audio/device",       "audio/device_type",       "audio/sample_rate",   "audio/buffer_size",
        "network/guest_mode", "general/touch_drum_size", "keys/fullscreen_key", "keys/borderless_key",
    };
    if (std::ranges::contains(LEFT_OUT, path)) {
        return false;
    }
    // The title does not carry the skin's Korean font (stage_content.py), and no other font has the letters: the
    // settings themselves could not be read any more. A "ko" in config.toml stays, for a skin with a font of its own.
    if (path == "general/language" && value == "ko") {
        return false;
    }
    return path != "video/target_fps" || value.empty() || value == "60";
}

int platform_download_connections() {
    return 1; // http_client.cpp takes one after another, and each has all its connections
}

bool platform_preload_song_previews() {
    return false;
}

// A full scan takes minutes with a big pack. L or R held at the start asks for one.
SongCacheUse platform_song_cache_use() {
    return rescan_songs ? SongCacheUse::RESCAN : SongCacheUse::TRUST;
}

void platform_prepare_song_preview(const std::filesystem::path& wave) {
    const auto u8 = wave.u8string();
    sound_files::prepare(std::string(u8.begin(), u8.end()));
}

bool platform_begin_part(unsigned part) {
    return gfx_citro3d::begin_part(part);
}

bool platform_begin_moving_part(uint32_t what, float x, float y, float fade) {
    return gfx_citro3d::begin_moving_part(what, x, y, fade);
}

void platform_end_part() {
    gfx_citro3d::end_part();
}

void platform_label_rounded(float x, float y) {
    gfx_citro3d::label_rounded(x, y);
}

void platform_label_unfinished() {
    gfx_citro3d::label_unfinished();
}

bool platform_character_pose_complete() {
    return !gfx_citro3d::show_finished_poses();
}

void platform_finish_character_poses() {
    gfx_citro3d::finish_poses();
}

bool platform_song_preview_ready(const std::filesystem::path& wave) {
    const auto u8 = wave.u8string();
    return sound_files::prepared(std::string(u8.begin(), u8.end()));
}

// Beside the loudness scan on the loaders' two cores, a folder took up to ten times as long to open.
void platform_player_waits_for_this_thread(bool waits) {
    yataidon_3ds_favour_this_worker(waits);
}

void platform_background_thread() {
    yataidon_3ds_background_worker();
}

void platform_new_threads_are_optional(bool optional) {
    yataidon_3ds_new_threads_are_optional(optional);
}

bool platform_retains_assets() {
    return false;
}

int64_t platform_clock_to_utc() {
    return http_client::clock_to_utc();
}

size_t platform_sound_cache_bytes() {
    return 0;
}

void platform_configure_allocator() {}

void platform_trim_heap() {}

void platform_read_texture_now(const Texture& texture) {
    gfx_citro3d::read_page_now(texture);
}

bool platform_touch_back_button() {
    return false;
}

std::optional<std::filesystem::path> platform_replay_file() {
    return std::nullopt;
}

void* platform_second_screen(int&, int&) {
    return nullptr;
}

bool platform_hold_second_screen(void* window) {
    return window == nullptr;
}

namespace {
    DrumBindings pad_drums[2]; // by player; main thread
    bool pad_drums_made = false;

    void make_pad_drums() {
        if (!global_data.config) {
            return;
        }
        constexpr int L = 9, ZL = 10, R = 11, ZR = 12;
        const auto lists = [](DrumBindings& drum) {
            return std::array{&drum.left_kat, &drum.left_don, &drum.right_don, &drum.right_kat};
        };
        pad_drums[0] = global_data.config->gamepad_1p;
        pad_drums[1] = global_data.config->gamepad_2p;
        // Practice mode has two drums to one console: the shoulders are the one that works its menu.
        if (global_data.current_screen == "GAME_PRACTICE") {
            const int playing = global_data.player_num == PlayerNum::P2 ? 1 : 0;
            for (std::vector<int>* buttons : lists(pad_drums[playing])) {
                std::erase_if(*buttons, [](int button) { return button >= L && button <= ZR; });
            }
            DrumBindings& second = pad_drums[1 - playing];
            second.left_kat = {L};
            second.left_don = {ZL};
            second.right_don = {ZR};
            second.right_kat = {R};
        }
        // The Circle Pad's four dons belong to whoever has the D-pad: left and up on the left of the drum's face, right
        // and down on its right. These are platform_init_window's back, leftstick, guide and rightstick.
        constexpr int PAD_LEFT = 13, PAD_UP = 16, PAD_RIGHT = 14, PAD_DOWN = 17;
        for (DrumBindings& drum : pad_drums) {
            const bool has_dpad = std::ranges::any_of(lists(drum), [](const std::vector<int>* buttons) {
                return std::ranges::any_of(*buttons, [](int button) { return button >= 1 && button <= 4; });
            });
            if (has_dpad) {
                drum.left_don.insert(drum.left_don.end(), {PAD_LEFT, PAD_UP});
                drum.right_don.insert(drum.right_don.end(), {PAD_RIGHT, PAD_DOWN});
            }
        }
        pad_drums_made = true;
    }
} // namespace

const DrumBindings* platform_pad_bindings(PlayerNum player) {
    return pad_drums_made ? &pad_drums[player == PlayerNum::P2 ? 1 : 0] : nullptr;
}

namespace {
    void default_drum_layout(DrumBindings& layout) {
        layout.left_kat = {1, 4, 9, 10};
        layout.left_don = {2, 3};
        layout.right_don = {6, 8};
        layout.right_kat = {5, 7, 11, 12};
    }

    constexpr int LAYOUT_VERSION = 2;
} // namespace

namespace {
    constexpr const char* DEFAULT_SKIN = "PyTaikoGreen";

    // Why load_skin() would fail with this skin, or nullptr. The game would end then on the screen that offers
    // downloads, which this console has none of.
    const char* skin_fault(const fs::path& name, const std::string& language) {
        if (name == DEFAULT_SKIN) {
            return nullptr;
        }
        if (name.empty() || name.has_parent_path() || name == "..") {
            return "it is no skin's name";
        }
        ensure_skin_extracted(name.string());
        const std::vector<fs::path> chain = resolve_skin_chain(fs::path("Skins") / name / "Graphics");
        std::error_code ec;
        for (const fs::path& graphics : chain) {
            if (!fs::exists(graphics / "skin_config.json", ec)) {
                return "it is not there, or a parent of it";
            }
        }
        static const std::unordered_map<std::string, std::string> family = {
            {"zh", "cn"},    {"ko", "kr"},    {"ja", "jp"},    {"zh_tw", "tw"},
            {"zh-tw", "tw"}, {"zh_cn", "cn"}, {"zh-cn", "cn"},
        };
        std::vector<std::string> fonts = {"font.ttf", "font_" + language + ".ttf"};
        if (const auto found = family.find(language); found != family.end()) {
            fonts.push_back("font_" + found->second + ".ttf");
        }
        for (const fs::path& graphics : chain) {
            for (const std::string& font : fonts) {
                if (fs::exists(graphics.parent_path() / "Fonts" / font, ec)) {
                    return nullptr;
                }
            }
        }
        return "neither it nor a parent of it has a font";
    }
} // namespace

namespace {
    void prepare_online(const Config& config) {
#if defined(NETWORK_ENABLED)
        if (config.network.online_play) {
            http_client::prepare(network_endpoint_url("/"));
        }
#else
        (void)config;
#endif
    }
} // namespace

void platform_config_defaults(Config& config) {
    config.keys.gamepad_menu_layout = true;
    config.general.touch_input = true;
    config.video.vsync = true;
    config.video.target_fps = 60;
    config.general.auto_update = false;
    config.general.skin_updater = false;
}

void platform_load_config(Config& config, const toml::table& file) {
    config.keys.gamepad_menu_layout = file["keys"]["gamepad_menu_layout"].value_or(true);
    const int layout_version = file["3ds"]["controller_layout_version"].value_or(0);
    if (layout_version < 1) {
        default_drum_layout(config.gamepad_1p);
        default_drum_layout(config.gamepad_2p);
    }
    // A config.toml from a computer says false: no A to confirm, no START or B to go back, and no setting to change it.
    // A file of layout version 1 may have kept that false, so it gets the layout once too.
    if (layout_version < LAYOUT_VERSION) {
        config.keys.gamepad_menu_layout = true;
    }
    // A file without this number has touch input off, from before the bottom screen had its drum: switch it on once.
    if (file["3ds"]["touch_drum_version"].value_or(0) < 1) {
        config.general.touch_input = true;
    }
    const auto choices = std::exchange(first_choices, std::nullopt);
    if (choices) {
        config.paths.skin = choices->skin;
        config.general.language = choices->language;
        config.network.online_play = choices->online;
    }
    if (const char* fault = skin_fault(config.paths.skin, config.general.language)) {
        if (!config.paths.skin.empty()) {
            spdlog::warn("The skin {} cannot be used, {}: {} instead", config.paths.skin.string(), fault, DEFAULT_SKIN);
        }
        config.paths.skin = DEFAULT_SKIN;
    }
    config.video.vsync = true;
    config.video.fullscreen = config.video.borderless = false;
    config.video.target_fps = 60;
    config.general.auto_update = false;
    config.general.skin_updater = false;
    // Another rate means resampling nearly every sound, and a computer's 192000 Hz leaves only 9 ms of sound queued.
    config.audio.sample_rate = AudioConfig{}.sample_rate;
    config.audio.buffer_size = AudioConfig{}.buffer_size;
    config.network.guest_mode = false;
#if defined(NETWORK_ENABLED)
    if (choices && choices->online_songs) {
        set_online_songs(config, true);
    }
    prepare_online(config);
#else
    config.network.online_play = config.network.sync_scores = false;
#endif
}

void platform_save_config(const Config& config, toml::table& file) {
    prepare_online(config);
    file.insert_or_assign("3ds", toml::table{{"controller_layout_version", LAYOUT_VERSION},
                                             {"touch_drum_version", 1},
                                             {"song_list_ahead", song_list_ahead},
                                             {"skin_url", skin_url}});
}
