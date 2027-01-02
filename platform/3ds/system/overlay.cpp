#include "overlay.h"

#include <3ds.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <malloc.h>
#include <mutex>
#include <new>
#include <string>
#include <sys/iosupport.h>

#include "../../../src/libs/global_data.h"
#include "../../../src/platform/platform.h"
#include "../files/datafs.h"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}
#include "../audio/audio_ndsp.h"
#include "../audio/sound_files.h"
#include "../files/card_log.h"
#include "../files/card_rest.h"
#include "../gfx/gfx_citro3d.h"
#include "../lua/lua_pacing.h"
#include "heap_count.h"
#include "threads.h"

namespace {

    PrintConsole log_console;
    const devoptab_t* console_device = nullptr;
    std::recursive_mutex console_mutex;
    bool ready = false;
    std::atomic<bool> console_on{false}; // written under console_mutex
    std::deque<std::string> recent_lines;
    constexpr size_t RECENT_LINES = 27;

    u64 frame_start_tick = 0;
    u64 second_start_tick = 0;
    int uptime_s = 0;
    void* main_thread = nullptr;

    double ticks_to_ms(u64 ticks) {
        return static_cast<double>(ticks) * 1000.0 / SYSCLOCK_ARM11;
    }

    [[gnu::format(printf, 1, 2)]] void print(const char* format, ...) {
        if (console_device == nullptr || !console_on) {
            return;
        }
        char text[256];
        va_list args;
        va_start(args, format);
        const int length = vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        if (length <= 0) {
            return;
        }
        std::scoped_lock lock(console_mutex);
        if (!console_on) {
            return;
        }
        consoleSelect(&log_console);
        console_device->write_r(_REENT, nullptr, text, std::min<size_t>(length, sizeof(text) - 1));
    }

    LightEvent second_passed;

    constexpr double LOW_HEAP_MB = 8.0;
    constexpr double CRITICAL_HEAP_MB = 3.5;
    constexpr int LOW_HEAP_PAUSE_S = 15;

    void watch_heap() {
        const double heap_mb = static_cast<double>(envGetHeapSize() - yataidon_3ds_heap_in_use()) / 1048576.0;
        // Little heap left: give back the sound files and collect Lua's garbage in steps. A whole collection stops the
        // game for 30 to 70 ms: only when running out is next, and again only once another 1 MB has gone.
        static double low_at_mb = LOW_HEAP_MB;
        static int low_at_s = -LOW_HEAP_PAUSE_S;
        static double whole_below_mb = CRITICAL_HEAP_MB;
        if (heap_mb >= CRITICAL_HEAP_MB + 1.0) {
            whole_below_mb = CRITICAL_HEAP_MB;
        }
        if (heap_mb < LOW_HEAP_MB && (heap_mb < low_at_mb - 1.0 || uptime_s - low_at_s >= LOW_HEAP_PAUSE_S)) {
            low_at_mb = heap_mb;
            low_at_s = uptime_s;
            sound_files::release_kept();
            const bool now = heap_mb < whole_below_mb;
            if (now) {
                whole_below_mb = heap_mb - 1.0;
            }
            lua_pacing::memory_low(now);
            std::printf("memory low (%.1f MB free): kept sounds released, Lua collected%s\n", heap_mb,
                        now ? " at once" : " in steps");
        }
    }

    constexpr int LOG_PAUSE_S = 3;

    void log_writer_main(void*) {
        int last_write_s = 0, now_s = 0;
        while (!yataidon_3ds_closing()) {
            if (LightEvent_WaitTimeout(&second_passed, 200'000'000LL) != 0) {
                continue;
            }
            now_s++;
            if (now_s - last_write_s >= LOG_PAUSE_S && card_log::waiting() && card_rest::now()) {
                last_write_s = now_s;
                card_log::write_out();
            }
        }
    }

} // namespace

namespace {

    std::atomic<uint32_t> frames_total{0};
    std::atomic<lua_State*> lua_running{nullptr};
    void lua_position_hook(lua_State* state, lua_Debug*);
    char lua_position[1024] = "";

    // Bypasses stdio so that a stuck log path cannot silence it.
    void watchdog_main(void*) {
        uint32_t seen = 0;
        int stalled_s = 0;
        while (true) {
            for (int i = 0; i < 10; i++) {
                if (yataidon_3ds_closing()) {
                    return;
                }
                svcSleepThread(100'000'000LL);
            }
            const uint32_t now = frames_total.load(std::memory_order_relaxed);
            stalled_s = now == seen && !platform_is_suspended() ? stalled_s + 1 : 0;
            // Scripts run without any hook, since a count hook slows every one of them. lua_sethook may be called from
            // another thread: the stand-alone interpreter does so from its signal handler.
            if (stalled_s == 0) {
                lua_position[0] = '\0';
            } else if (stalled_s % 4 == 3) {
                if (lua_State* state = lua_running.load()) {
                    lua_sethook(state, lua_position_hook, LUA_MASKCOUNT, 1);
                }
            }
            seen = now;
            if (stalled_s >= 3 && stalled_s % 2 == 1) {
                const datafs::Counters files = datafs::counters();
                const size_t heap_used = yataidon_3ds_heap_in_use();
                char line[256];
                const int length = snprintf(
                    line, sizeof(line),
                    "no frame for %d s (after frame %lu): files rom=%u sd=%u written=%u stat=%u dirs=%u entries=%u, "
                    "threads=%d, heap used %.1f MB",
                    stalled_s, static_cast<unsigned long>(now), files.rom_opens, files.sd_opens, files.sd_writes,
                    files.stats, files.dir_opens, files.dir_entries, yataidon_3ds_threads_created(),
                    static_cast<double>(heap_used) / 1048576.0);
                svcOutputDebugString(line, length);
            }
            if (stalled_s == 11) {
                if (std::FILE* file = std::fopen("sdmc:/3ds/YataiDON/freeze.txt", "w")) {
                    static std::FILE* out;
                    out = file;
                    std::fprintf(out, "%s git %s\n", YATAIDON_BUILD_LABEL, YATAIDON_GIT_HASH);
                    yataidon_3ds_report_standstill([](const char* text) { std::fprintf(out, "%s\n", text); });
                    std::fprintf(out, "%s\n", lua_position);
                    std::fclose(file);
                }
            }
        }
    }

} // namespace

namespace overlay {

    void init() {
        consoleInit(GFX_BOTTOM, &log_console);
        console_device = devoptab_list[STD_OUT];
        ready = true;
        second_start_tick = frame_start_tick = svcGetSystemTick();
        main_thread = getThreadLocalStorage();
        yataidon_3ds_this_is_the_main_thread();
        LightEvent_Init(&second_passed, RESET_ONESHOT);
        // Both end when the game closes. The log's writer has the system core; failing that, it runs on this one below
        // the main thread, while that waits for the screen.
        if (yataidon_3ds_start_lasting_thread(log_writer_main, 48 * 1024, 0x31, 1, 0, nullptr)) {
            card_log::has_writer();
        }
        yataidon_3ds_start_lasting_thread(watchdog_main, 16 * 1024, 0x18, 0, 0, nullptr);
    }

    void log_line(std::string_view line) {
        if (!ready) {
            return;
        }
        {
            std::scoped_lock lock(console_mutex);
            recent_lines.emplace_back(line.substr(0, 200));
            if (recent_lines.size() > RECENT_LINES) {
                recent_lines.pop_front();
            }
        }
        print("%.*s\n", static_cast<int>(std::min<size_t>(line.size(), 200)), line.data());
    }

    void bottom_changed(bool drum) {
        std::scoped_lock lock(console_mutex);
        console_on = !drum;
        if (drum) {
            return;
        }
        consoleInit(GFX_BOTTOM, &log_console);
        print("\x1b[33;1m%s\x1b[0m\n(ZL+ZR+START+SELECT: drum)\n\n", YATAIDON_BUILD_LABEL);
        for (const std::string& line : recent_lines) {
            print("%s\n", line.c_str());
        }
    }

    bool watched() {
        return console_on.load(std::memory_order_relaxed);
    }

    void toggle_bottom() {
        gfx_citro3d::request_bottom_drum(!gfx_citro3d::bottom_drum_requested());
    }

    void frame_end() {
        audio_ndsp::tell_player(global_data.current_screen);
        lua_running.store(nullptr); // a Lua error can jump out past a LuaCall
        frames_total.fetch_add(1, std::memory_order_relaxed);
        const u64 now = svcGetSystemTick();
        if (now - second_start_tick >= SYSCLOCK_ARM11) {
            second_start_tick = now;
            uptime_s++;
            watch_heap();
            LightEvent_Signal(&second_passed);
        }
    }

    void still_here() {
        frames_total.fetch_add(1, std::memory_order_relaxed);
        frame_start_tick = svcGetSystemTick();
    }

    void frame_started() {
        frame_start_tick = svcGetSystemTick();
    }

    double frame_elapsed_ms() {
        return ticks_to_ms(svcGetSystemTick() - frame_start_tick);
    }

} // namespace overlay

// Every entry into Lua from the game goes through one of these three (linked with --wrap), so that the watchdog knows
// which state the main thread is in.
extern "C" {
int __real_lua_pcallk(lua_State* state, int args, int results, int handler, lua_KContext context, lua_KFunction k);
void __real_lua_callk(lua_State* state, int args, int results, lua_KContext context, lua_KFunction k);
int __real_lua_resume(lua_State* state, lua_State* from, int args, int* results);
}

namespace {

    void lua_position_hook(lua_State* state, lua_Debug*) {
        lua_sethook(state, nullptr, 0, 0);
        luaL_traceback(state, state, "no frame: Lua is at", 0);
        if (const char* text = lua_tostring(state, -1)) {
            std::snprintf(lua_position, sizeof(lua_position), "%s", text);
        }
        lua_pop(state, 1);
    }

    struct LuaCall {
        const bool on_main = getThreadLocalStorage() == main_thread;
        lua_State* const outer = on_main ? lua_running.load(std::memory_order_relaxed) : nullptr;
        explicit LuaCall(lua_State* state) {
            if (on_main) {
                lua_running.store(state, std::memory_order_relaxed);
            }
        }
        ~LuaCall() {
            if (on_main) {
                lua_running.store(outer, std::memory_order_relaxed);
            }
        }
    };

} // namespace

extern "C" int __wrap_lua_pcallk(lua_State* state, int args, int results, int handler, lua_KContext context,
                                 lua_KFunction k) {
    const LuaCall call(state);
    return __real_lua_pcallk(state, args, results, handler, context, k);
}

extern "C" void __wrap_lua_callk(lua_State* state, int args, int results, lua_KContext context, lua_KFunction k) {
    const LuaCall call(state);
    __real_lua_callk(state, args, results, context, k);
}

extern "C" int __wrap_lua_resume(lua_State* state, lua_State* from, int args, int* results) {
    const LuaCall call(state);
    return __real_lua_resume(state, from, args, results);
}

// Linked with --wrap for operator new and new[]: a std::bad_alloc with much free is a fragmented heap, one without is a
// full one.
namespace {
    void report_failed_allocation(std::size_t size, const void* caller) {
        static bool reported = false;
        if (reported) {
            return;
        }
        reported = true;
        // Found by halving: everything allocated is freed at once.
        std::size_t low = 0, high = 128u << 20;
        while (high - low > 16 * 1024) {
            const std::size_t middle = low + (high - low) / 2;
            if (void* block = std::malloc(middle)) {
                asm volatile("" : : "r"(block) : "memory"); // or the compiler drops the pair as useless
                std::free(block);
                low = middle;
            } else {
                high = middle;
            }
        }
        const struct mallinfo heap = mallinfo();
        char line[200];
        const int length = std::snprintf(
            line, sizeof(line),
            "out of memory: %lu kB asked; heap %lu kB in use, %lu kB free, largest free "
            "block %lu kB; asked at %p",
            static_cast<unsigned long>(size / 1024), static_cast<unsigned long>(heap.uordblks / 1024),
            static_cast<unsigned long>(heap.fordblks / 1024), static_cast<unsigned long>(low / 1024), caller);
        svcOutputDebugString(line, length);
        std::printf("%s\n", line);
    }
} // namespace

extern "C" void* __real__Znwj(std::size_t size);
extern "C" void* __real__Znaj(std::size_t size);

extern "C" void* __wrap__Znwj(std::size_t size) {
    try {
        return __real__Znwj(size);
    } catch (const std::bad_alloc&) {
        report_failed_allocation(size, __builtin_return_address(0));
        throw;
    }
}

extern "C" void* __wrap__Znaj(std::size_t size) {
    try {
        return __real__Znaj(size);
    } catch (const std::bad_alloc&) {
        report_failed_allocation(size, __builtin_return_address(0));
        throw;
    }
}
