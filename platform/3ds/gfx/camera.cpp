// The service is slow to answer, so a worker does everything it is asked; the main thread only swaps two textures,
// except in system_event.
#include <3ds.h>
#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <spdlog/spdlog.h>
#include <thread>
#include <utility>

#include "../system/threads.h"
#include "gfx_citro3d.h"
#include "libs/gfx.h"
#include "platform/platform.h"

namespace {
    constexpr CAMU_Size SIZE = SIZE_DS_LCD;
    constexpr int WIDTH = 256, HEIGHT = 192;
    constexpr u32 PICTURE_BYTES = WIDTH * HEIGHT * sizeof(u16);
    constexpr u32 PORT = PORT_CAM1;
    constexpr s64 MS = 1'000'000;
    constexpr s64 PICTURE_WAIT = 100 * MS;
    constexpr int MOST_WAITS = 20;
    constexpr int MOST_TRIES = 3;
    constexpr Result NO_PICTURES = MAKERESULT(RL_PERMANENT, RS_CANCELED, RM_APPLICATION, RD_TIMEOUT);

    enum Away : unsigned {
        HOME_MENU = 1,
        ASLEEP = 2
    };
    enum class Picture {
        FREE,
        FILLING, // the worker's
        READY,   // the main thread may take it
        SHOWN    // the main thread's, and the GPU's
    };

    struct Shared {
        const u64 opened = svcGetSystemTick();
        std::atomic<bool> stop{false};
        std::atomic<unsigned> away{0};
        std::atomic<Result> failure{0};
        std::mutex writing;
        std::atomic<Picture> state[2] = {Picture::FREE, Picture::FREE};
        u16* texels[2] = {};
        u16* taken[2] = {}; // linear memory: the camera fills one while the other is laid out
        int tries = 0;

        ~Shared() {
            for (u16* buffer : taken) {
                if (buffer != nullptr) {
                    linearFree(buffer);
                }
            }
        }
        bool ending() const { return stop || yataidon_3ds_closing(); }
        bool wanted() const { return !ending() && away == 0; }
    };

    // The service serves one of us at a time: a worker that is switching off may still be there when the next starts.
    std::atomic<bool> service_taken{false};
    std::atomic<bool> camera_on{false};

    constexpr u8 TILE_X[8] = {0, 1, 4, 5, 16, 17, 20, 21};
    constexpr u8 TILE_Y[8] = {0, 2, 8, 10, 32, 34, 40, 42};

    void lay_out(const u16* in, u16* out) {
        static_assert(WIDTH % 8 == 0 && HEIGHT % 8 == 0);
        for (int y = 0; y < HEIGHT; y++) {
            u16* const row = out + (y / 8) * 8 * WIDTH + TILE_Y[y % 8];
            for (int x = 0; x < WIDTH; x += 8, in += 8) {
                u16* const tile = row + x * 8;
                for (int i = 0; i < 8; i++) {
                    tile[TILE_X[i]] = in[i];
                }
            }
        }
        in -= WIDTH;
        for (int x = 0; x < WIDTH; x++) {
            out[HEIGHT * WIDTH + (x / 8) * 64 + TILE_X[x % 8]] = in[x];
        }
    }

    void hand_over(Shared& shared, const u16* taken) {
        int into = -1;
        for (const Picture usable : {Picture::FREE, Picture::READY}) {
            for (int i = 0; i < 2 && into < 0; i++) {
                Picture expected = usable;
                into = shared.state[i].compare_exchange_strong(expected, Picture::FILLING) ? i : -1;
            }
        }
        if (into < 0) {
            return;
        }
        {
            std::scoped_lock lock(shared.writing);
            if (shared.stop) {
                return;
            }
            // Nothing of the buffer from before the camera wrote it may be left in the CPU's cache.
            GSPGPU_InvalidateDataCache(taken, PICTURE_BYTES);
            lay_out(taken, shared.texels[into]);
            GSPGPU_FlushDataCache(shared.texels[into], PICTURE_BYTES + 8 * WIDTH * sizeof(u16));
        }
        Picture older = Picture::READY;
        shared.state[1 - into].compare_exchange_strong(older, Picture::FREE);
        shared.state[into] = Picture::READY;
    }

    void close_handle(Handle& handle) {
        if (handle != 0) {
            svcCloseHandle(handle);
            handle = 0;
        }
    }

    Result take_pictures(Shared& shared, Handle broken, Handle& arrived, s16 unit) {
        int into = 0;
        const auto receive = [&] { return CAMU_SetReceiving(&arrived, shared.taken[into], PORT, PICTURE_BYTES, unit); };
        for (const u16* buffer : shared.taken) { // what the memory's last owner left in the CPU's cache
            GSPGPU_FlushDataCache(buffer, PICTURE_BYTES);
        }
        Result result = receive();
        if (R_SUCCEEDED(result)) {
            result = CAMU_StartCapture(PORT);
        }
        for (int waits = 0; R_SUCCEEDED(result) && shared.wanted();) {
            const Handle events[] = {broken, arrived};
            s32 which = -1;
            result = svcWaitSynchronizationN(&which, events, 2, false, PICTURE_WAIT);
            if (R_FAILED(result)) {
                break;
            }
            if (R_DESCRIPTION(result) == RD_TIMEOUT) {
                result = ++waits < MOST_WAITS ? 0 : NO_PICTURES;
            } else if (which == 0) {
                close_handle(arrived);
                CAMU_ClearBuffer(PORT);
                result = ++waits < MOST_WAITS ? receive() : NO_PICTURES;
                if (R_SUCCEEDED(result)) {
                    result = CAMU_StartCapture(PORT);
                }
            } else {
                close_handle(arrived);
                const u16* const taken = shared.taken[into];
                into = 1 - into;
                result = receive(); // first: the next picture is already on its way
                hand_over(shared, taken);
                waits = 0;
                shared.tries = 0;
            }
        }
        return result;
    }

    Result run_camera(Shared& shared) {
        Result result = camInit();
        if (R_FAILED(result)) {
            return result;
        }
        Handle broken = 0, arrived = 0;
        u32 unit = 0;
        const auto done = [&](Result step) {
            result = step;
            return R_SUCCEEDED(step);
        };
        CAMU_SetNoiseFilter(SELECT_IN1, true);
        CAMU_SetAutoExposure(SELECT_IN1, true);
        CAMU_SetAutoWhiteBalance(SELECT_IN1, true);
        if (done(CAMU_SetSize(SELECT_IN1, SIZE, CONTEXT_A)) &&
            done(CAMU_SetOutputFormat(SELECT_IN1, OUTPUT_RGB_565, CONTEXT_A)) &&
            done(CAMU_SetFrameRate(SELECT_IN1, FRAME_RATE_30)) && done(CAMU_SetTrimming(PORT, false)) &&
            done(CAMU_GetMaxBytes(&unit, WIDTH, HEIGHT)) && done(CAMU_SetTransferBytes(PORT, unit, WIDTH, HEIGHT)) &&
            done(CAMU_Activate(SELECT_IN1)) && done(CAMU_GetBufferErrorInterruptEvent(&broken, PORT)) &&
            done(CAMU_ClearBuffer(PORT))) {
            result = take_pictures(shared, broken, arrived, static_cast<s16>(unit));
        }
        CAMU_StopCapture(PORT);
        bool busy = true;
        for (int i = 0; i < 50 && R_SUCCEEDED(CAMU_IsBusy(&busy, PORT)) && busy; i++) {
            svcSleepThread(MS);
        }
        CAMU_ClearBuffer(PORT);
        close_handle(arrived);
        close_handle(broken);
        CAMU_Activate(SELECT_NONE);
        camExit();
        return result;
    }

    void worker_main(const std::shared_ptr<Shared>& shared) {
        while (service_taken.exchange(true)) {
            if (shared->ending()) {
                return;
            }
            svcSleepThread(10 * MS);
        }
        srvSetBlockingPolicy(true); // an error, not a wait, if somebody else has the camera
        while (!shared->ending()) {
            Result result = 0;
            camera_on = true; // before the look at `away`: system_event sets that first and then looks here
            if (shared->wanted()) {
                result = run_camera(*shared);
            }
            camera_on = false;
            if (R_FAILED(result) && ++shared->tries >= MOST_TRIES) {
                shared->failure = result;
                break;
            }
            svcSleepThread(R_FAILED(result) ? 200 * MS : 20 * MS);
        }
        service_taken = false;
    }

    // Main thread. The Home Menu's own camera, or a sleeping console, must not find ours running: the camera is off
    // before the system goes on. The worker notices within a picture's time.
    void system_event(APT_HookType type, void* param) {
        Shared& shared = *static_cast<Shared*>(param);
        switch (type) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP:
            shared.away |= type == APTHOOK_ONSLEEP ? ASLEEP : HOME_MENU;
            for (int i = 0; i < 500 && camera_on; i++) {
                svcSleepThread(MS);
            }
            break;
        case APTHOOK_ONRESTORE:
            shared.away = 0;
            break;
        case APTHOOK_ONWAKEUP:
            shared.away &= ~ASLEEP;
            break;
        default:
            break;
        }
    }

    class InnerCamera final : public PlatformCamera {
    public:
        InnerCamera() = default;
        InnerCamera(const InnerCamera&) = delete;
        InnerCamera& operator=(const InnerCamera&) = delete;

        ~InnerCamera() override {
            if (hooked) {
                aptUnhook(&cookie);
            }
            shared->stop = true;
            // The worker is not waited for: it switches the camera off by itself and ends (at the program's end,
            // yataidon_3ds_at_closing waits). Only a picture it is just writing is let finish.
            std::scoped_lock lock(shared->writing);
            for (const Texture& picture : pictures) {
                unload_texture(picture);
            }
        }

        bool start() {
            for (int i = 0; i < 2; i++) {
                shared->taken[i] = static_cast<u16*>(linearAlloc(PICTURE_BYTES));
                pictures[i] = gfx_citro3d::make_live_picture(WIDTH, HEIGHT, shared->texels[i]);
                if (shared->taken[i] == nullptr || pictures[i].id == 0) {
                    spdlog::warn("WebCamera: no memory for the camera's pictures");
                    return false;
                }
            }
            static bool told = false;
            if (!std::exchange(told, true)) {
                yataidon_3ds_at_closing([] {
                    for (int i = 0; i < 100 && service_taken; i++) {
                        svcSleepThread(10 * MS);
                    }
                });
            }
            // Detached: threads.c keeps its stack back until it is surely off it, and nothing is left to join.
            std::thread(worker_main, shared).detach();
            aptHook(&cookie, system_event, shared.get());
            hooked = true;
            return true;
        }

        const Texture* update() override {
            if (const Result result = shared->failure.exchange(0); result != 0) {
                spdlog::warn("WebCamera: the inner camera failed ({:08X})", static_cast<u32>(result));
            }
            if (retiring >= 0 && !gfx_citro3d::may_be_drawing(pictures[retiring])) {
                shared->state[retiring] = Picture::FREE;
                retiring = -1;
            }
            for (int i = 0; i < 2 && retiring < 0; i++) {
                Picture expected = Picture::READY;
                if (i != shown && shared->state[i].compare_exchange_strong(expected, Picture::SHOWN)) {
                    if (shown < 0) {
                        spdlog::info("WebCamera: inner camera {}x{}, first picture after {} ms", WIDTH, HEIGHT,
                                     (svcGetSystemTick() - shared->opened) * 1000 / SYSCLOCK_ARM11);
                    }
                    retiring = shown;
                    shown = i;
                    break;
                }
            }
            return shown >= 0 ? &pictures[shown] : nullptr;
        }

    private:
        std::shared_ptr<Shared> shared = std::make_shared<Shared>();
        Texture pictures[2] = {};
        int shown = -1;
        int retiring = -1; // shown until just now: the GPU may still read it
        aptHookCookie cookie = {};
        bool hooked = false;
    };
} // namespace

std::unique_ptr<PlatformCamera> platform_open_camera() {
    try {
        auto camera = std::make_unique<InnerCamera>();
        if (camera->start()) {
            return camera;
        }
    } catch (const std::exception& error) { // no thread, or no memory
        spdlog::warn("WebCamera: the inner camera could not be opened: {}", error.what());
    }
    return nullptr;
}
