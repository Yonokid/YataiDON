#include "platform_emscripten.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/webaudio.h>
#include <spdlog/spdlog.h>
#include <unistd.h>
#include <vector>

#include "../libs/gfx.h"
#include "../libs/gfx/sdl_compat.h"
#include "platform.h"

std::filesystem::path platform_get_working_directory() {
    spdlog::info("Emscripten: using virtual FS root as working directory");
    return std::filesystem::path("/");
}

void platform_install_crash_handlers() {
    // Emscripten doesn't have traditional signal handling
    // Errors are caught by JS console/window.onerror
    auto handler = [](int) { _exit(0); };
    std::signal(SIGINT, handler);
    std::signal(SIGTERM, handler);
}

void platform_close_window() {
    close_window();
}

int emscripten_run_main_loop(void (*run_frame)()) {
    // emscripten_set_main_loop never returns
    emscripten_set_main_loop(run_frame, 0, 1);
    return 0;
}

// The wasm heap and WebGL memory are too tight to keep assets between screens.
bool platform_retains_assets() {
    return false;
}

struct PlatformAudioDevice {
    EMSCRIPTEN_WEBAUDIO_T context = 0;
    PlatformMixCallback mix = nullptr;
    void* mix_context = nullptr;
    std::vector<float> interleaved;
    void* worklet_stack = nullptr;
};

namespace {
    constexpr uint32_t WORKLET_STACK_SIZE = 256 * 1024;
    constexpr const char* WORKLET_PROCESSOR = "yataidon-mix";

    std::atomic<EMSCRIPTEN_WEBAUDIO_T> live_audio_context{0};

    // Runs on the browser's audio thread, so the mix keeps going while the main thread is busy.
    bool audio_worklet_process(int, const AudioSampleFrame*, int num_outputs, AudioSampleFrame* outputs, int,
                               const AudioParamFrame*, void* user_data) {
        auto* device = static_cast<PlatformAudioDevice*>(user_data);
        if (num_outputs < 1 || outputs[0].numberOfChannels < 2) {
            return true;
        }
        const int frames = outputs[0].samplesPerChannel;
        float* interleaved = device->interleaved.data();
        device->mix(interleaved, static_cast<unsigned int>(frames), device->mix_context);
        float* left = outputs[0].data;
        float* right = left + frames;
        for (int i = 0; i < frames; i++) {
            left[i] = interleaved[i * 2];
            right[i] = interleaved[i * 2 + 1];
        }
        return true;
    }

    void audio_worklet_processor_created(EMSCRIPTEN_WEBAUDIO_T context, bool success, void* user_data) {
        if (!success) {
            spdlog::error("Web audio: failed to create the worklet processor");
            return;
        }
        int output_channels[1] = {2};
        EmscriptenAudioWorkletNodeCreateOptions options{};
        options.numberOfInputs = 0;
        options.numberOfOutputs = 1;
        options.outputChannelCounts = output_channels;
        EMSCRIPTEN_AUDIO_WORKLET_NODE_T node = emscripten_create_wasm_audio_worklet_node(
            context, WORKLET_PROCESSOR, &options, audio_worklet_process, user_data);
        emscripten_audio_node_connect(node, context, 0, 0);
        emscripten_resume_audio_context_sync(context);
    }

    void audio_worklet_thread_started(EMSCRIPTEN_WEBAUDIO_T context, bool success, void* user_data) {
        if (!success) {
            spdlog::error("Web audio: failed to start the worklet thread");
            return;
        }
        WebAudioWorkletProcessorCreateOptions options{};
        options.name = WORKLET_PROCESSOR;
        emscripten_create_wasm_audio_worklet_processor_async(context, &options, audio_worklet_processor_created,
                                                             user_data);
    }

    // Browsers keep an AudioContext suspended until a user gesture resumes it.
    void resume_audio_on_gesture() {
        const EMSCRIPTEN_WEBAUDIO_T context = live_audio_context.load();
        if (context && emscripten_audio_context_state(context) != AUDIO_CONTEXT_STATE_RUNNING) {
            emscripten_resume_audio_context_sync(context);
        }
    }

    void install_audio_resume_handlers() {
        static bool installed = false;
        if (installed) {
            return;
        }
        installed = true;
        emscripten_set_mousedown_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true,
                                          [](int, const EmscriptenMouseEvent*, void*) {
                                              resume_audio_on_gesture();
                                              return false;
                                          });
        emscripten_set_keydown_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true,
                                        [](int, const EmscriptenKeyboardEvent*, void*) {
                                            resume_audio_on_gesture();
                                            return false;
                                        });
        emscripten_set_touchend_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true,
                                         [](int, const EmscriptenTouchEvent*, void*) {
                                             resume_audio_on_gesture();
                                             return false;
                                         });
    }
} // namespace

PlatformAudioDevice* platform_open_audio(PlatformMixCallback mix, void* context, double& sample_rate,
                                         unsigned long& frames) {
    EmscriptenWebAudioCreateAttributes attributes{};
    attributes.latencyHint = "interactive";
    attributes.renderSizeHint = AUDIO_CONTEXT_RENDER_SIZE_DEFAULT;
    const EMSCRIPTEN_WEBAUDIO_T audio_context = emscripten_create_audio_context(&attributes);
    if (!audio_context) {
        spdlog::warn("Web audio: no AudioContext, falling back to SDL audio");
        return nullptr;
    }

    auto* device = new PlatformAudioDevice();
    device->context = audio_context;
    device->mix = mix;
    device->mix_context = context;
    const int quantum = emscripten_audio_context_quantum_size(audio_context);
    device->interleaved.resize(static_cast<size_t>(quantum) * 2);
    device->worklet_stack = std::aligned_alloc(16, WORKLET_STACK_SIZE);

    sample_rate = emscripten_audio_context_sample_rate(audio_context);
    frames = static_cast<unsigned long>(quantum);
    live_audio_context.store(audio_context);
    install_audio_resume_handlers();
    emscripten_start_wasm_audio_worklet_thread_async(audio_context, device->worklet_stack, WORKLET_STACK_SIZE,
                                                     audio_worklet_thread_started, device);
    spdlog::info("Web audio: AudioWorklet, {} Hz, stereo, {} frames", sample_rate, frames);
    return device;
}

void platform_close_audio(PlatformAudioDevice* device) {
    if (!device) {
        return;
    }
    live_audio_context.store(0);
    emscripten_destroy_audio_context(device->context);
    // the device is leaked, since the audio thread may still be inside a quantum that reads it
}

bool platform_threaded_renderer() {
    return false;
}

double platform_game_time_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool platform_is_suspended() {
    return false;
}

void platform_initialize_after_window() {
    SDL_SetWindowFillDocument(main_window(), true);
}

void* platform_second_screen(int&, int&) {
    return nullptr;
}

bool platform_hold_second_screen(void* window) {
    return window == nullptr;
}

bool platform_touch_back_button() {
    return false;
}

std::optional<std::filesystem::path> platform_replay_file() {
    const std::filesystem::path file = "/replay/replay.json"; // written by platform/web/replay.js
    std::error_code ec;
    return std::filesystem::is_regular_file(file, ec) ? std::optional(file) : std::nullopt;
}

bool platform_sync_file(const std::filesystem::path&) {
    return true;
}

bool platform_offers_setting(std::string_view path, std::string_view) {
    // The browser owns the window, frame pacing and audio device; there is no FFmpeg or song folder.
    static constexpr std::string_view hidden[] = {
        "video/fullscreen",    "video/borderless",    "video/vsync",   "video/target_fps",  "video/song_videos",
        "keys/fullscreen_key", "keys/borderless_key", "keys/exit_key", "audio/device_type", "audio/device",
        "audio/sample_rate",   "audio/buffer_size",   "paths/tja_path"};
    return std::ranges::find(hidden, path) == std::end(hidden);
}
