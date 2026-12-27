#include "gfx.h"

#include <algorithm>
#include <bgfx/bgfx.h>
#include <bx/math.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <spdlog/spdlog.h>
#include <string>
#include <utility>
#include <vector>

#include "../platform/platform.h"
#include "gfx/sdl_compat.h"
#include "gfx_bgfx/internal.h"

using namespace gfx_bgfx;

namespace gfx_bgfx {

    const bgfx::Caps* caps = nullptr;
    Pass pass;
    unsigned submits_this_frame = 0;
    bool screen_drawn = false;
    uint64_t cur_blend = 0;
    uint64_t custom_separate_blend = 0;
    Scissor cur_scissor;
    std::array<float, 16> cur_model{};
    bool in_3d = false;

} // namespace gfx_bgfx

namespace {

    SDL_Window* window = nullptr;
#ifdef __APPLE__
    SDL_MetalView metal_view = nullptr;
#endif
    unsigned window_flags = 0;
    bool should_close = false;
    std::string renderer_preference = "auto";
    uint32_t reset_flags = BGFX_RESET_NONE;

    uint8_t max_frame_latency() {
#if defined(__APPLE__) && !defined(YATAIDON_PLATFORM_IOS)
        if (reset_flags & BGFX_RESET_VSYNC) {
            return 2;
        }
#endif
        return 0; // bgfx's default
    }

    // frame / pass state
    bool frame_open = false;
    bgfx::ViewId next_view = 0;

    struct SecondScreen {
        void* window = nullptr;
        int width = 0, height = 0;
        unsigned target = 0;
    } second;

    void window_pixels(int& w, int& h) {
        SDL_GetWindowSizeInPixels(window, &w, &h);
    }

} // namespace

namespace gfx_bgfx {

    uint32_t advance_frame(uint8_t flags) {
        const auto frame = bgfx::frame(flags);
        advance_skin_frames();
        reset_batch_buffers();
        return frame;
    }

    uint64_t blend_state(int mode) {
        switch (mode) {
        case blend_mode::ADDITIVE:
            return BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_SRC_ALPHA, BGFX_STATE_BLEND_ONE);
        case BLEND_MULTIPLIED:
            return BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_DST_COLOR, BGFX_STATE_BLEND_INV_SRC_ALPHA);
        case BLEND_ADD_COLORS:
            return BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_ONE);
        case BLEND_SUBTRACT_COLORS:
            return BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_ONE) |
                   BGFX_STATE_BLEND_EQUATION(BGFX_STATE_BLEND_EQUATION_SUB);
        case BLEND_ALPHA_PREMULTIPLY:
            return BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_INV_SRC_ALPHA);
        case blend_mode::CUSTOM_SEPARATE:
            return custom_separate_blend;
        default:
            return BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_SRC_ALPHA, BGFX_STATE_BLEND_INV_SRC_ALPHA);
        }
    }

    void open_pass(unsigned target, bool clear, Color clear_color) {
        flush();
        // A view still empty (no draw, no clear) is reconfigured instead of spending a new id.
        const bool reuse = frame_open && pass.submits == 0 && !pass.clear;
        if (!frame_open) {
            next_view = 0;
            frame_open = true;
        }
        if (reuse) {
        } else if (next_view >= caps->limits.maxViews - 1) {
            static bool warned = false;
            if (!warned) {
                spdlog::warn("bgfx: out of views this frame; later passes share the last one");
                warned = true;
            }
        } else {
            pass.view = next_view++;
        }
        pass.target = target;
        pass.clear = clear;
        pass.submits = 0;
        if (const TargetSlot* t = target ? &targets[target - 1] : nullptr) {
            pass.width = t->width;
            pass.height = t->height;
            pass.flip = !t->window && !caps->originBottomLeft;
        } else {
            window_pixels(pass.width, pass.height);
            pass.flip = false;
        }
        bgfx::setViewMode(pass.view, bgfx::ViewMode::Sequential);
        bgfx::setViewFrameBuffer(pass.view,
                                 target ? targets[target - 1].fb : bgfx::FrameBufferHandle BGFX_INVALID_HANDLE);
        bgfx::setViewRect(pass.view, 0, 0, static_cast<uint16_t>(pass.width), static_cast<uint16_t>(pass.height));
        bgfx::setViewClear(pass.view, clear ? BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH : BGFX_CLEAR_NONE,
                           static_cast<uint32_t>(clear_color.r) << 24 | static_cast<uint32_t>(clear_color.g) << 16 |
                               static_cast<uint32_t>(clear_color.b) << 8 | clear_color.a,
                           1.0f, 0);
        float proj[16];
        const float bottom = pass.flip ? 0.0f : static_cast<float>(pass.height);
        const float top = pass.flip ? static_cast<float>(pass.height) : 0.0f;
        bx::mtxOrtho(proj, 0.0f, static_cast<float>(pass.width), bottom, top, -1.0f, 1.0f, 0.0f,
                     caps->homogeneousDepth);
        bgfx::setViewTransform(pass.view, nullptr, proj);
        if (clear) {
            bgfx::touch(pass.view); // so the clear happens even without draws
            screen_drawn |= target == 0;
        }
        cur_scissor = {};
    }

} // namespace gfx_bgfx

namespace {

    void native_handles(void*& nwh, void*& ndt, bgfx::NativeWindowHandleType::Enum& type) {
#ifdef YATAIDON_USE_SDL2 // no window properties: the platform's renderer bridge takes the SDL window
        nwh = window;
        ndt = nullptr;
        type = bgfx::NativeWindowHandleType::Default;
#else
        SDL_PropertiesID props = SDL_GetWindowProperties(window);
#ifdef __ANDROID__
        ndt = nullptr;
        nwh = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
        type = bgfx::NativeWindowHandleType::Default;
        return;
#endif
#ifdef _WIN32
        ndt = nullptr;
        nwh = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
        type = bgfx::NativeWindowHandleType::Default;
        return;
#endif
#ifdef __APPLE__
        // bgfx's Metal renderer draws into a CAMetalLayer handed over as the window handle.
        (void)props;
        if (!metal_view) {
            metal_view = SDL_Metal_CreateView(window);
        }
        ndt = nullptr;
        nwh = metal_view ? SDL_Metal_GetLayer(metal_view) : nullptr;
        type = bgfx::NativeWindowHandleType::Default;
        return;
#endif
        if (std::strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
            ndt = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
            nwh = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
            type = bgfx::NativeWindowHandleType::Wayland;
        } else {
            ndt = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
            nwh = reinterpret_cast<void*>(
                static_cast<uintptr_t>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)));
            type = bgfx::NativeWindowHandleType::Default;
        }
#endif
    }

    constexpr std::pair<const char*, bgfx::RendererType::Enum> RENDERERS[] = {
        {"vulkan", bgfx::RendererType::Vulkan},         {"opengl", bgfx::RendererType::OpenGL},
        {"opengles", bgfx::RendererType::OpenGLES},     {"direct3d11", bgfx::RendererType::Direct3D11},
        {"direct3d12", bgfx::RendererType::Direct3D12}, {"metal", bgfx::RendererType::Metal},
    };

    std::vector<bgfx::RendererType::Enum> renderer_candidates() {
        if (renderer_preference != "auto") {
            const char* name = renderer_preference.c_str();
            for (const auto& [key, type] : RENDERERS) {
                if (SDL_strcasecmp(name, key) == 0) {
                    return {type};
                }
            }
            spdlog::warn("bgfx: unknown renderer '{}' (vulkan, opengl, opengles, direct3d11, direct3d12, metal), "
                         "using the default order",
                         name);
        }
#ifdef __APPLE__
        return {bgfx::RendererType::Metal};
#else
        return {bgfx::RendererType::OpenGL, bgfx::RendererType::Vulkan, bgfx::RendererType::OpenGLES};
#endif
    }

    void reset_backbuffer() {
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        bgfx::SwapChain sc;
        bgfx::NativeWindowHandleType::Enum type;
        native_handles(sc.nwh, sc.ndt, type);
        sc.width = static_cast<uint32_t>(w);
        sc.height = static_cast<uint32_t>(h);
        sc.maxFrameLatency = max_frame_latency();
        bgfx::reset(reset_flags, &sc);
    }

    // Path that marks a capture for load_image_from_screen instead of a file.
    constexpr const char* SCREEN_CAPTURE = "yataidon:screen";
    std::mutex capture_mutex; // the callback may run on the render thread
    Image captured_screen;
    bool frame_presented = false; // by load_image_from_screen, ahead of swap_screen_buffer

    Image take_captured_screen() {
        std::scoped_lock lock(capture_mutex);
        return std::exchange(captured_screen, {});
    }

    // Logs bgfx errors and saves requested screenshots as PNG (RGBA, top row first).
    struct Callback : bgfx::CallbackI {
        void fatal(const char* file, uint16_t line, bgfx::Fatal::Enum, const char* str) override {
            spdlog::critical("bgfx fatal {}:{}: {}", file, line, str);
            std::abort();
        }
        void traceVargs(const char*, uint16_t, const char*, va_list) override {}
        void profilerBegin(const char*, uint32_t, const char*, uint16_t) override {}
        void profilerBeginLiteral(const char*, uint32_t, const char*, uint16_t) override {}
        void profilerEnd() override {}
        // Vulkan pipeline caches, so pipelines compile once per machine instead of on every run.
        static std::string cache_path(uint64_t id) { return "cache/bgfx/" + std::to_string(id) + ".bin"; }
        uint32_t cacheReadSize(uint64_t id) override {
            std::error_code ec;
            const auto size = std::filesystem::file_size(cache_path(id), ec);
            return ec ? 0 : static_cast<uint32_t>(size);
        }
        bool cacheRead(uint64_t id, void* data, uint32_t size) override {
            std::ifstream f(cache_path(id), std::ios::binary);
            return f.read(static_cast<char*>(data), size) && f.gcount() == size;
        }
        void cacheWrite(uint64_t id, const void* data, uint32_t size) override {
            std::error_code ec;
            std::filesystem::create_directories("cache/bgfx", ec);
            std::ofstream(cache_path(id), std::ios::binary).write(static_cast<const char*>(data), size);
        }
        void screenShot(const char* path, uint32_t w, uint32_t h, uint32_t pitch, bgfx::TextureFormat::Enum format,
                        const void* data, uint32_t, bool yflip) override {
            Image img = gen_image_color(static_cast<int>(w), static_cast<int>(h), Color::BLACK);
            auto* out = static_cast<uint8_t*>(img.data);
            const bool bgra = format == bgfx::TextureFormat::BGRA8;
            for (uint32_t y = 0; y < h; y++) {
                const auto* row = static_cast<const uint8_t*>(data) + (yflip ? h - 1 - y : y) * pitch;
                for (uint32_t x = 0; x < w; x++) {
                    uint8_t* o = out + (y * w + x) * 4;
                    o[0] = row[x * 4 + (bgra ? 2 : 0)];
                    o[1] = row[x * 4 + 1];
                    o[2] = row[x * 4 + (bgra ? 0 : 2)];
                    o[3] = 255;
                }
            }
            if (std::strcmp(path, SCREEN_CAPTURE) == 0) {
                std::scoped_lock lock(capture_mutex);
                unload_image(std::exchange(captured_screen, img));
                return;
            }
            export_image(img, path);
            unload_image(img);
            spdlog::info("bgfx: saved {}", path);
        }
        void captureBegin(uint32_t, uint32_t, uint32_t, bgfx::TextureFormat::Enum, bool) override {}
        void captureEnd() override {}
        void captureFrame(const void*, uint32_t) override {}
    } callback;

    // Debug aid: YATAIDON_BGFX_SHOT="3,8:/tmp/shot" saves /tmp/shot0.png at 3 s, /tmp/shot1.png at 8 s.
    std::vector<double> shot_times;
    std::string shot_prefix;
    size_t shot_index = 0;

    void parse_shot_env() {
        const char* env = std::getenv("YATAIDON_BGFX_SHOT");
        const char* colon = env ? std::strchr(env, ':') : nullptr;
        if (!colon) {
            return;
        }
        shot_prefix = colon + 1;
        for (const char* p = env; p < colon; p = std::strchr(p, ',') ? std::strchr(p, ',') + 1 : colon) {
            shot_times.push_back(std::strtod(p, nullptr));
        }
    }

    void maybe_request_shot() {
        if (shot_index < shot_times.size() && SDL_GetTicks() / 1000.0 >= shot_times[shot_index]) {
            const std::string path = shot_prefix + std::to_string(shot_index++) + ".png";
            bgfx::requestScreenShot(BGFX_INVALID_HANDLE, path.c_str());
        }
    }

    // affine 2D camera as a bgfx (column-major) matrix, matching raylib's GetCameraMatrix2D
    std::array<float, 16> camera_matrix(const Camera2D& cam) {
        const float s = sinf(cam.rotation * deg2rad) * cam.zoom, c = cosf(cam.rotation * deg2rad) * cam.zoom;
        const float tx = cam.offset.x - (c * cam.target.x - s * cam.target.y);
        const float ty = cam.offset.y - (s * cam.target.x + c * cam.target.y);
        return {c, s, 0, 0, -s, c, 0, 0, 0, 0, 1, 0, tx, ty, 0, 1};
    }

    void sync_second_screen() {
        int w = 0, h = 0;
        void* win = platform_second_screen(w, h);
        if (win == second.window && w == second.width && h == second.height) {
            return;
        }
        if (second.target) {
            destroy_handle(targets[second.target - 1].fb);
            second.target = 0;
            advance_frame(BGFX_FRAME_FLUSH);
        }
        second = {};
        if (!win || w <= 0 || h <= 0 || !platform_hold_second_screen(win)) {
            platform_hold_second_screen(nullptr);
            return;
        }
        bgfx::SwapChain sc;
        sc.nwh = win;
        sc.width = static_cast<uint32_t>(w);
        sc.height = static_cast<uint32_t>(h);
        sc.formatDepthStencil = bgfx::TextureFormat::Count;
        const auto fb = bgfx::createFrameBuffer(sc);
        if (!bgfx::isValid(fb)) {
            spdlog::warn("bgfx: second screen swap chain failed ({}x{})", w, h);
            platform_hold_second_screen(nullptr);
            second = {win, w, h, 0};
            return;
        }
        second = {win, w, h, add_slot(TargetSlot{.fb = fb, .width = w, .height = h, .window = true})};
    }

} // namespace

// ---- window ---------------------------------------------------------------------------

SDL_Window* main_window() {
    return window;
}

void set_window_flags(unsigned flags) {
    window_flags = flags;
}

void set_renderer_preference(const char* name) {
    renderer_preference = name ? name : "auto";
}

std::vector<std::string> available_renderers() {
    bgfx::RendererType::Enum supported[bgfx::RendererType::Count];
    const uint8_t count = bgfx::getSupportedRenderers(bgfx::RendererType::Count, supported);
    std::vector<std::string> names;
    for (const auto& [name, type] : RENDERERS) {
#ifdef __APPLE__
        if (type != bgfx::RendererType::Metal) {
            continue;
        }
#endif
        if (std::find(supported, supported + count, type) != supported + count) {
            names.emplace_back(name);
        }
    }
    return names;
}

void quiet_raylib_log() {}

void disable_exit_key() {}

void init_window(int width, int height, const char* title) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        spdlog::critical("SDL video init failed: {}", SDL_GetError());
        std::abort();
    }
#ifdef YATAIDON_USE_SDL2
    window = SDL_CreateWindow(title, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, width, height,
                              (window_flags & window_flag::RESIZABLE) ? SDL_WINDOW_RESIZABLE : 0);
#else
    SDL_WindowFlags sdl_flags = (window_flags & window_flag::RESIZABLE) ? SDL_WINDOW_RESIZABLE : 0;
    if (window_flags & window_flag::HIGHDPI) {
        sdl_flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
    }
#ifdef __APPLE__
    sdl_flags |= SDL_WINDOW_METAL;
#endif
    window = SDL_CreateWindow(title, width, height, sdl_flags);
#endif
    if (!window) {
        spdlog::critical("SDL_CreateWindow failed: {}", SDL_GetError());
        std::abort();
    }
    if (!platform_threaded_renderer()) {
        bgfx::renderFrame();
    }

    bgfx::Init init;
    native_handles(init.swapChain.nwh, init.swapChain.ndt, init.platformData.type);
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    init.swapChain.width = static_cast<uint32_t>(w);
    init.swapChain.height = static_cast<uint32_t>(h);
    reset_flags = (window_flags & window_flag::VSYNC) ? BGFX_RESET_VSYNC : BGFX_RESET_NONE;
    init.reset = reset_flags;
    init.swapChain.maxFrameLatency = max_frame_latency();
    init.callback = &callback;
    parse_shot_env();
    bool started = false;
    for (const auto type : renderer_candidates()) {
        init.type = type;
        if (bgfx::init(init)) {
            started = true;
            break;
        }
        spdlog::warn("bgfx: {} init failed", bgfx::getRendererName(type));
    }
    if (!started) {
        spdlog::critical("bgfx init failed");
        std::abort();
    }
    caps = bgfx::getCaps();
    spdlog::info("bgfx: {} renderer, {}x{}", bgfx::getRendererName(bgfx::getRendererType()), w, h);
    if (const char* dbg = std::getenv("YATAIDON_BGFX_DEBUG")) {
        bgfx::setDebug(std::strtol(dbg, nullptr, 10) ? BGFX_DEBUG_STATS : BGFX_DEBUG_NONE);
    }

    init_shaders();
    init_2d();
    init_3d();

    set_separate_alpha_blend();
    cur_blend = blend_state(BLEND_ALPHA);
    cur_model = identity;
}

void close_window() {
    shutdown_2d();
    shutdown_textures();
    shutdown_shaders();
    shutdown_3d();
    bgfx::shutdown();
    clear_skin_frames();
#ifdef __APPLE__
    if (metal_view) {
        SDL_Metal_DestroyView(metal_view);
        metal_view = nullptr;
    }
#endif
    SDL_DestroyWindow(window);
    window = nullptr;
}

void poll_window_events() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) { // window events only; input reads SDL through event watches
        if (e.type == SDL_EVENT_QUIT) {
            should_close = true;
#ifdef YATAIDON_USE_SDL2
        } else if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
#else
        } else if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
#endif
            reset_backbuffer();
        }
    }
}

bool window_should_close() {
    return should_close;
}

void toggle_fullscreen() {
    SDL_SetWindowFullscreen(window, !is_window_fullscreen());
}

void toggle_borderless_windowed() {
    toggle_fullscreen(); // SDL3 fullscreen without a display mode is borderless desktop, as raylib's SDL path
}

bool is_window_fullscreen() {
    return (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
}

void set_window_size(int width, int height) {
    SDL_SetWindowSize(window, width, height);
}

int get_screen_width() {
    int w = 0;
    SDL_GetWindowSize(window, &w, nullptr);
    return w;
}

int get_screen_height() {
    int h = 0;
    SDL_GetWindowSize(window, nullptr, &h);
    return h;
}

int get_render_width() {
    if (pass.target) { // like raylib: the render target's size while one is bound
        return pass.width;
    }
    int w = 0, h = 0;
    window_pixels(w, h);
    return w;
}

int get_render_height() {
    if (pass.target) {
        return pass.height;
    }
    int w = 0, h = 0;
    window_pixels(w, h);
    return h;
}

int get_monitor_refresh_rate() {
#ifdef YATAIDON_USE_SDL2
    SDL_DisplayMode storage{};
    const SDL_DisplayMode* mode =
        SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(window), &storage) == 0 ? &storage : nullptr;
#else
    const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
#endif
    return mode ? static_cast<int>(mode->refresh_rate) : 0;
}

// ---- frame / passes -------------------------------------------------------------------

void begin_drawing() {
    frame_presented = false;
    open_pass(0);
    cur_model = identity;
}

void end_drawing() {
    flush();
}

void swap_screen_buffer() {
    if (std::exchange(frame_presented, false)) {
        return;
    }
    flush();
    if (!screen_drawn) { // the backbuffer still needs a pass to be presented
        if (pass.target != 0) {
            open_pass(0);
        }
        bgfx::touch(pass.view);
    }
    screen_drawn = false;
    clear_pending_uploads(); // uploaded by this frame
    submits_this_frame = 0;
    maybe_request_shot();
    advance_frame();
    frame_open = false;
    pass.target = 0;
    sync_second_screen();
}

Image load_image_from_screen() {
    unload_image(take_captured_screen()); // one that arrived after an earlier call gave up
    bgfx::requestScreenShot(BGFX_INVALID_HANDLE, SCREEN_CAPTURE);
    swap_screen_buffer(); // bgfx captures the frame it is given
    frame_presented = true;
    Image image = take_captured_screen();
    for (int i = 0; i < 3 && !image.data; i++) { // a render thread delivers during a later frame
        advance_frame(BGFX_FRAME_FLUSH);
        image = take_captured_screen();
    }
    if (!image.data) {
        spdlog::warn("bgfx: the screen capture did not arrive");
    }
    return image;
}

bool begin_second_screen() {
    if (!second.target) {
        return false;
    }
    open_pass(second.target, true, Color::BLACK);
    return true;
}

void end_second_screen() {
    open_pass(0);
}

void clear_background(Color color) {
    open_pass(pass.target, true, color);
}

void begin_texture_mode(RenderTarget target) {
    open_pass(target.id);
    cur_model = identity;
}

void end_texture_mode() {
    open_pass(0);
    cur_model = identity;
}

// ---- state ----------------------------------------------------------------------------

void begin_scissor_mode(int x, int y, int width, int height) {
    if (pass.flip) {
        y = pass.height - (y + height);
    }
    if (x < 0) {
        width += x;
        x = 0;
    }
    if (y < 0) {
        height += y;
        y = 0;
    }
    Scissor s{true, static_cast<uint16_t>(x), static_cast<uint16_t>(y), static_cast<uint16_t>(std::max(width, 0)),
              static_cast<uint16_t>(std::max(height, 0))};
    if (!(s == cur_scissor)) {
        flush();
        cur_scissor = s;
    }
}

void end_scissor_mode() {
    if (cur_scissor.on) {
        flush();
        cur_scissor = {};
    }
}

void begin_blend_mode(int mode) {
    const uint64_t b = blend_state(mode);
    if (b != cur_blend) {
        flush();
        cur_blend = b;
    }
}

void end_blend_mode() {
    begin_blend_mode(BLEND_ALPHA);
}

void set_separate_alpha_blend() {
    custom_separate_blend = BGFX_STATE_BLEND_FUNC_SEPARATE(BGFX_STATE_BLEND_SRC_ALPHA, BGFX_STATE_BLEND_INV_SRC_ALPHA,
                                                           BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_INV_SRC_ALPHA);
}

void begin_mode_2d(Camera2D camera) {
    flush();
    cur_model = camera_matrix(camera);
}

void end_mode_2d() {
    flush();
    cur_model = identity;
}

Vec2 get_world_to_screen_2d(Vec2 p, Camera2D camera) {
    const auto m = camera_matrix(camera);
    return {m[0] * p.x + m[4] * p.y + m[12], m[1] * p.x + m[5] * p.y + m[13]};
}

Vec2 get_screen_to_world_2d(Vec2 p, Camera2D camera) {
    const auto m = camera_matrix(camera);
    const float det = m[0] * m[5] - m[4] * m[1];
    if (det == 0.0f) {
        return {};
    }
    const float x = p.x - m[12], y = p.y - m[13];
    return {(m[5] * x - m[4] * y) / det, (m[0] * y - m[1] * x) / det};
}
