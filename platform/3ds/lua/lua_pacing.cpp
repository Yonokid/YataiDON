// Linked with --wrap=lua_gc and --wrap=lua_close. The game asks for generational mode and whole collections, which cost
// about 30 ms here. Instead the collector runs incrementally, after a frame has been handed to the GPU, for as long as
// the frame has time left. Whole collections happen only between two screens; while a screen loads the collector runs
// by itself.
#include "lua_pacing.h"

#include <3ds.h>
#include <algorithm>
#include <climits> // before lua.h: luaconf.h looks for LLONG_MAX, which only this header is sure to define
#include <cstdarg>
#include <cstdio>
#include <iterator>

#include "../system/overlay.h"
#include "lua_calls.h"
#include "lua_heap.h"

extern "C" {
#include <lgc.h>
#include <lstate.h>
#include <lua.h>

int __real_lua_gc(lua_State* state, int what, ...);
void __real_lua_close(lua_State* state);
int __wrap_lua_gc(lua_State* state, int what, ...);
void __wrap_lua_close(lua_State* state);
}

namespace {

    // A basic step marks about 6 KB or sweeps about 400 objects: a fraction of a millisecond.
    constexpr int STEP_MULTIPLIER = 100;
    constexpr int STEP_SIZE_LOG2 = 6;
    constexpr int PAUSE_PERCENT = 200;
    // No step starts once a frame is this old, and a frame gives at most SLICE_MS. The refresh ends at 16.7 ms; a step
    // takes less than one.
    constexpr double DEADLINE_MS = 14.5;
    constexpr double SLICE_MS = 3.0;
    constexpr double BEHIND_SLICE_MS = 1.0;
    constexpr double LAST_CALL_MS = 15.0;
    // A frame this old has missed its screen anyway: it gets a slice if it can still make the next one (LATE_LIMIT_MS)
    // or has missed that too. Otherwise a run of slow frames collects nothing and the heap runs out.
    constexpr double LATE_MS = 17.0;
    constexpr double LATE_LIMIT_MS = 31.0;
    constexpr int START_KB = 256;
    // Scripts hold textures, whose memory Lua does not count.
    constexpr int IDLE_FRAMES = 120;
    constexpr int FORCE_KB = 2048; // the heap has little room: it runs out with Lua at 10 MB

    lua_State* paced = nullptr; // the game's state; main thread only
    bool by_itself = true;
    bool in_cycle = false;
    bool collect_asked = false;
    int left_kb = 0;
    int idle_frames = 0;
    enum Phase {
        MARK,
        ATOMIC,
        SWEEP,
        FINALIZERS,
        START,
        PHASES
    };
    const char* const PHASE_NAMES[PHASES] = {"mark", "atomic", "sweep", "finalizers", "start"};

    Phase phase_now() {
        const int state = G(paced)->gcstate;
        return state == GCSpropagate                           ? MARK
               : state == GCSenteratomic || state == GCSatomic ? ATOMIC
               : state == GCScallfin                           ? FINALIZERS
               : state == GCSpause                             ? START
                                                               : SWEEP;
    }

    double ticks_to_ms(u64 ticks) {
        return static_cast<double>(ticks) * 1000.0 / SYSCLOCK_ARM11;
    }

    // Lua keeps its objects in one list, newest first. When marking is done it frees, in one piece, every
    // unused object at the head of that list up to the first one in use: with scripts that make hundreds of
    // short-lived objects a frame and hardly a lasting one, that is everything made since the last cycle
    // (4 ms in one step in song select). So each frame a new object that is in
    // use is put at the head, held by a table in the registry; the rest of the list is freed in small steps.
    const char holder_key = 0;

    void put_head_marker() {
        if (!lua_checkstack(paced, 3)) {
            return;
        }
        if (lua_rawgetp(paced, LUA_REGISTRYINDEX, &holder_key) != LUA_TTABLE) {
            lua_pop(paced, 1);
            lua_createtable(paced, 1, 0);
            lua_pushvalue(paced, -1);
            lua_rawsetp(paced, LUA_REGISTRYINDEX, &holder_key);
        }
        lua_createtable(paced, 0, 0);
        lua_rawseti(paced, -2, 1);
        lua_pop(paced, 1);
    }

    void cycle_finished() {
        in_cycle = false;
        collect_asked = false;
        idle_frames = 0;
        left_kb = __real_lua_gc(paced, LUA_GCCOUNT);
    }

} // namespace

void lua_pacing::frame_end(double elapsed_ms, bool behind) {
    if (paced == nullptr) {
        return;
    }
    const double slice_ms = behind ? BEHIND_SLICE_MS : SLICE_MS;
    const u64 start = svcGetSystemTick();
    if (by_itself) {
        // The screen is up: from here on the collector waits for this function. A cycle it has begun goes on; where it
        // still waits for memory to grow, none is started.
        __real_lua_gc(paced, LUA_GCSTOP);
        by_itself = false;
        in_cycle = G(paced)->gcstate != GCSpause;
    }
    put_head_marker();
    const int now_kb = __real_lua_gc(paced, LUA_GCCOUNT);
    const u64 setup_end = svcGetSystemTick();
    int steps_taken = 0;
    u64 slowest_step = 0;
    Phase slowest_phase = START;
    if (!in_cycle &&
        (collect_asked || ++idle_frames >= IDLE_FRAMES || now_kb >= left_kb + std::max(left_kb / 8, START_KB))) {
        in_cycle = true;
    }
    if (in_cycle) {
        const bool force = now_kb >= left_kb + std::max(left_kb, FORCE_KB);
        for (int steps = 0;; steps++) {
            const double used = ticks_to_ms(svcGetSystemTick() - start);
            // A late frame still gives one step while it can make the screen, so that a run of heavy
            // frames slows a cycle down instead of stopping it.
            const bool one_more = steps == 0 && elapsed_ms + used < LAST_CALL_MS;
            const double now_ms = elapsed_ms + used;
            const bool late = elapsed_ms >= LATE_MS;
            const bool past_limit =
                late ? elapsed_ms < LATE_LIMIT_MS && now_ms >= LATE_LIMIT_MS : now_ms >= DEADLINE_MS;
            if (!force && !one_more && (used >= slice_ms || past_limit)) {
                break;
            }
            const Phase phase = phase_now();
            const u64 step_start = svcGetSystemTick();
            const bool finished = __real_lua_gc(paced, LUA_GCSTEP, 0) != 0;
            const u64 step_ticks = svcGetSystemTick() - step_start;
            if (step_ticks > slowest_step) {
                slowest_step = step_ticks;
                slowest_phase = phase;
            }
            steps_taken++;
            if (finished) {
                cycle_finished();
                break;
            }
        }
    }
    const u64 spent = svcGetSystemTick() - start;
    if (ticks_to_ms(spent) >= 10.0 && overlay::watched()) {
        std::printf("gc frame: %.1f ms (before the steps %.1f ms, %d steps, slowest %.1f ms in %s, frame at %.1f ms)\n",
                    ticks_to_ms(spent), ticks_to_ms(setup_end - start), steps_taken, ticks_to_ms(slowest_step),
                    PHASE_NAMES[slowest_phase], elapsed_ms);
    }
}

void lua_pacing::frame_dropped() {
    if (paced == nullptr) {
        return;
    }
    // In this order: the whole collection ends by setting when the next cycle starts (PAUSE_PERCENT), and starting the
    // collector again after it would make that at once.
    __real_lua_gc(paced, LUA_GCRESTART);
    __real_lua_gc(paced, LUA_GCCOLLECT);
    cycle_finished();
    by_itself = true;
    lua_heap_trim();
}

extern "C" int __wrap_lua_gc(lua_State* state, int what, ...) {
    va_list arguments;
    va_start(arguments, what);
    int result = 0;
    switch (what) {
    case LUA_GCGEN:
    case LUA_GCINC:
        // The game's choice of mode marks its state as the one to pace.
        paced = state;
        by_itself = true;
        in_cycle = false;
        collect_asked = false;
        result = __real_lua_gc(state, LUA_GCINC, PAUSE_PERCENT, STEP_MULTIPLIER, STEP_SIZE_LOG2);
        left_kb = __real_lua_gc(state, LUA_GCCOUNT);
        lua_calls::bindings_ready(state);
        break;
    case LUA_GCCOLLECT:
        if (state == paced) {
            // Done between screens (frame_dropped); inside a screen it becomes a cycle in steps.
            collect_asked = true;
        } else {
            result = __real_lua_gc(state, what);
        }
        break;
    case LUA_GCSTOP:
    case LUA_GCRESTART:
        if (state != paced) {
            result = __real_lua_gc(state, what);
        }
        break;
    case LUA_GCSTEP:
    case LUA_GCSETPAUSE:
    case LUA_GCSETSTEPMUL:
        result = __real_lua_gc(state, what, va_arg(arguments, int));
        break;
    default: // the counts and LUA_GCISRUNNING take no argument
        result = __real_lua_gc(state, what);
        break;
    }
    va_end(arguments);
    return result;
}

extern "C" void __wrap_lua_close(lua_State* state) {
    if (state == paced) {
        paced = nullptr;
    }
    void* heap = nullptr;
    const bool ours = lua_getallocf(state, &heap) == lua_heap_alloc;
    __real_lua_close(state);
    if (ours) {
        lua_heap_close(static_cast<lua_heap*>(heap));
    }
}

// Whoever makes a state sets what happens on a panic (sol2 does); warnings stay off, as luaL_newstate has them.
extern "C" lua_State* __real_luaL_newstate(void);
extern "C" lua_State* __wrap_luaL_newstate(void) {
    lua_heap* heap = lua_heap_open();
    if (heap == nullptr) {
        return __real_luaL_newstate();
    }
    lua_State* state = lua_newstate(lua_heap_alloc, heap);
    if (state == nullptr) {
        lua_heap_close(heap);
    }
    return state;
}

void lua_pacing::memory_low(bool now) {
    if (paced == nullptr || by_itself) {
        return;
    }
    if (now) {
        __real_lua_gc(paced, LUA_GCCOLLECT); // a stopped collector still collects when asked to
        cycle_finished();
    } else {
        collect_asked = true;
    }
    lua_heap_trim();
}
