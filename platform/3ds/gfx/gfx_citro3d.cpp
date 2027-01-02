// 2D drawing through citro3d. Draws are batched in order and sent when the texture, blend mode or scissor changes; the
// camera is applied to the vertices on the CPU. Textures hold colour multiplied by alpha (compressed pages excepted,
// see set_colour_mode).

#include "gfx_citro3d.h"

#include <3ds.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <citro3d.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <numbers>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../../src/libs/gfx.h"
#include "../../../src/libs/gfx/glyph_lookup.h"
#include "../../../src/libs/gfx/mesh_bounds.h"
#include "../../../src/libs/gfx/sdl_compat.h"
#include "../../../src/libs/gfx/texture.h"
#include "../../../src/libs/input/input.h"
#include "../input/keyboard.h"
#include "../lua/lua_pacing.h"
#include "../network/http_connection.h"
#include "../system/overlay.h"
#include "baked.h"
#include "etc1.h"
#include "picture_queue.h"

extern const unsigned char sprite_shbin_data[];
extern const size_t sprite_shbin_data_size;
extern const unsigned char chara_shbin_data[];
extern const size_t chara_shbin_data_size;
extern const unsigned char outline_shbin_data[];
extern const size_t outline_shbin_data_size;

extern "C" {
void __real_GX_BindQueue(gxCmdQueue_s* queue);
void __real_gfxScreenSwapBuffers(gfxScreen_t screen, bool stereo);
bool __wrap_gspPresentBuffer(unsigned screen, unsigned pair, const void* left, const void* right, u32 stride, u32 mode);
}

namespace {

    constexpr int SCREEN_WIDTH = 400;
    constexpr int SCREEN_HEIGHT = 240;
    constexpr int BOTTOM_WIDTH = 320;
    using gfx_citro3d::texture_scale;
    constexpr int MAX_TEXTURE = 1024; // the GPU's limit
    constexpr int MIN_TEXTURE = 8;
    constexpr int MAX_VERTICES = 6 * 4096;
    constexpr size_t MAX_SLOTS = 16384;
    constexpr int TEXT_LINE_SPACING = 2; // raylib's default, matches measure_text_ex
    constexpr float DEG2RAD = std::numbers::pi_v<float> / 180.0f;

    // raylib's numbers, which skins may pass through the facade
    constexpr int BLEND_ALPHA = 0, BLEND_MULTIPLIED = 2, BLEND_ADD_COLORS = 3, BLEND_SUBTRACT_COLORS = 4,
                  BLEND_ALPHA_PREMULTIPLY = 5;

    struct Vertex {
        float x, y;
        float u, v;
        uint8_t r, g, b, a;
    };
    static_assert(sizeof(Vertex) == 20);

    struct Gpu {
        C3D_Tex tex{};
        int refs = 0;
        uint32_t used_serial = 0;
        uint64_t page_key = 0;
        uint16_t width = 0, height = 0;
        // A page's pixels can always be read again, so it can be put out to make room.
        std::atomic<bool> resident{false};
        bool broken = false;
        const baked::Manifest* manifest = nullptr;
        uint32_t page_index = 0;
        uint32_t bytes = 0;
        // ETC1 / ETC1A4 pages hold the colour itself; everything else is colour multiplied by alpha.
        GPU_TEXCOLOR format = GPU_RGBA8;
        bool straight = false;
        struct {
            float x0 = 0.0f, y0 = 0.0f, x1 = 1e6f, y1 = 1e6f;
            void clear() { x0 = y0 = 1e6f, x1 = y1 = 0.0f; }
            void add(float left, float top, float right, float bottom) {
                x0 = std::min(x0, left), y0 = std::min(y0, top);
                x1 = std::max(x1, right), y1 = std::max(y1, bottom);
            }
        } drawn;
        // A texture reusing this address, or new pixels in this one, get another number.
        uint32_t pixels_id = next_pixels_id++;
        static inline std::atomic<uint32_t> next_pixels_id{1};
    };

    // Pages load with their pictures up to PAGE_BUDGET; past it, and if marked rarely needed, they wait for their first
    // draw. Above PAGE_CAP the longest undrawn page goes. The budget is above what one song needs (a battle: 33.1 MB):
    // a read in a song freezes the picture for 130 to 190 ms.
    constexpr size_t PAGE_BUDGET = 37u << 20;
    constexpr size_t PAGE_CAP = 39u << 20;

    struct Slot {
        Gpu* gpu = nullptr;
        float scale_x = 0, scale_y = 0;
        float trim_x0 = 0, trim_y0 = 0, trim_x1 = 0, trim_y1 = 0;
        float page_dx = 0, page_dy = 0;
        float inv_w = 0, inv_h = 0;
        int stored_w = 0, stored_h = 0;
        bool live = false;
        bool bottom_up = false; // a render target's: the game asks for it upside down to have it upright
        bool model_picture = false;
        bool pixel_exact = false;
        uint16_t outline_count = 0;
        const baked::Outline* outlines = nullptr;
    };

    enum class ShaderKind : uint8_t {
        FREE,
        RECOLOUR,
        PLAIN,
        OUTLINE,
        TINT,
    };
    struct ShaderInfo {
        ShaderKind kind = ShaderKind::FREE;
        float source[3] = {0, 0, 0}, target[3] = {0, 0, 0};
        float amount = 0.0f;     // TINT: how far the picture is darkened first
        float outline_px = 0.0f; // OUTLINE: in the target's pixels
    };
    // This GPU has no fragment shaders: colortransform.fs is done on the CPU, into copies kept per picture and colour
    // pair.
    struct Recoloured {
        Slot slot;
        uint32_t used_serial = 0;
    };
    constexpr size_t MAX_RECOLOURED = 128;

    gfx_citro3d::Counters frame; // main thread

    bool ready = false;
    bool in_frame = false;
    // Counts frames. A Gpu texture drawn in frame N may be read by the GPU until frame N+1 has begun.
    uint32_t serial = 1;

    C3D_RenderTarget* top_target = nullptr;
    // Asked for at any time, changed at the start of a frame, when the GPU is done with the last one.
    C3D_RenderTarget* bottom_target = nullptr;
    C3D_Mtx bottom_projection;
    bool bottom_drum_wanted = true;
    bool bottom_drum = false;
    bool on_bottom = false;
    struct RenderTex {
        C3D_RenderTarget* target = nullptr;
        C3D_Mtx projection;
        Gpu* gpu = nullptr;
        int width = 0, height = 0;
        unsigned texture_id = 0;
    };
    std::unordered_map<unsigned, RenderTex> render_textures; // main thread
    RenderTex* on_texture = nullptr;

    using gfx_citro3d::Vertex3D;
    int8_t to_byte(float unit) {
        return static_cast<int8_t>(std::clamp(unit, -1.0f, 1.0f) * 127.0f);
    }
    static_assert(sizeof(Vertex3D) == 24);
    struct MeshGpu {
        Vertex3D* vertices = nullptr; // linear memory
        // Written into the copy the GPU is not reading, then drawn.
        Vertex3D* spare = nullptr;
        bool spare_is_front = false;
        uint16_t* indices = nullptr; // linear memory
        int vertex_count = 0, index_count = 0;
        bool posed = false;
        bool bounded = false;
        Vec3 lower{}, upper{};
        Vertex3D* front() const { return spare_is_front ? spare : vertices; }
    };
    std::unordered_map<unsigned, MeshGpu> meshes_3d; // by Mesh::vaoId; main thread
    unsigned next_mesh_id = 1;
    std::vector<MeshGpu> meshes_to_free;
    DVLB_s* chara_binary = nullptr;
    shaderProgram_s chara_program;
    std::vector<u32> chara_words;
    DVLB_s* outline_binary = nullptr;
    shaderProgram_s outline_program;
    std::vector<u32> outline_words;
    struct Program3D {
        shaderProgram_s* program = nullptr;
        int projection = -1, modelview = -1, uvmap = -1, outline = -1;
    };
    Program3D chara_3d, outline_3d;
    const Program3D* cur_3d = nullptr;
    C3D_Mtx projection_3d;
    float units_per_pixel_3d = 1.0f; // of the camera, for the outline's width
    bool chara_ready = false;
    void* texture_depth = nullptr;
    u32 texture_depth_size = 0;
    std::vector<void*> vram_to_free;
    bool in_3d = false;
    bool depth_ok = false;
    C3D_Mtx view_3d;
    // citro3d stops the program when a render target is deleted inside a frame (a new song's background
    // replaces the last one mid-frame): deleted when the frame has ended.
    std::vector<C3D_RenderTarget*> targets_to_delete;
    void delete_targets() {
        for (C3D_RenderTarget* target : targets_to_delete) {
            C3D_RenderTargetDelete(target);
        }
        targets_to_delete.clear();
    }
    int target_w = SCREEN_WIDTH, target_h = SCREEN_HEIGHT;
    constexpr u32 TOP_TRANSFER = GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                 GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                 GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                                 GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
    DVLB_s* shader_binary = nullptr;
    shaderProgram_s shader_program;
    std::vector<u32> shader_words;
    int projection_location = -1;
    C3D_Mtx projection;
    Vertex* vertices = nullptr;
    int vertex_count = 0;
    int batch_start = 0;

    Gpu* white = nullptr;
    Gpu* cur_gpu = nullptr;
    bool cur_straight = false; // the colour combiner multiplies the texture's colour by its alpha
    int cur_blend = BLEND_ALPHA;
    bool premultiply_tint = true;
    struct Scissor {
        bool on = false;
        int x = 0, y = 0, w = 0, h = 0;
        bool operator==(const Scissor&) const = default;
    } cur_scissor;
    int discard = 0; // > 0 inside a render target or a 3D scene
    u32 clear_colour = 0x000000FF;
    // The camera: screen = (a c tx; b d ty) * world
    float cam_a = 1, cam_b = 0, cam_c = 0, cam_d = 1, cam_tx = 0, cam_ty = 0;

    std::mutex texture_mutex;
    std::vector<Slot> slots; // reserved once and never reallocated, so the draw path reads it without the lock
    std::vector<uint32_t> free_slots;
    std::unordered_map<uint64_t, Gpu*> pages;
    std::vector<Gpu*> retired;
    std::vector<ShaderInfo> shaders{1};
    const ShaderInfo* cur_recolour = nullptr;
    float cur_tint_scale = 1.0f;
    Color cur_tint_added = {0, 0, 0, 0};
    std::unordered_map<uint64_t, Recoloured> recoloured;
    std::atomic<size_t> page_bytes{0};
    std::atomic<uint32_t> page_ins_late{0};
    std::atomic<int> texture_live{0};
    std::atomic<int> failed{0};
    unsigned next_render_texture_id = 1;

    Font default_font;

    int power_of_two(int value) {
        int size = MIN_TEXTURE;
        while (size < value) {
            size *= 2;
        }
        return size;
    }

    Gpu* make_gpu(int width, int height, GPU_TEXCOLOR format = GPU_RGBA8) {
        Gpu* gpu = new Gpu;
        if (!ready || !C3D_TexInit(&gpu->tex, static_cast<u16>(width), static_cast<u16>(height), format)) {
            delete gpu;
            if (failed.fetch_add(1) < 5) {
                std::printf("gfx: no GPU memory for a %dx%d texture (%.1f MB of linear memory free)\n", width, height,
                            static_cast<double>(linearSpaceFree()) / 1048576.0);
            }
            return nullptr;
        }
        C3D_TexSetFilter(&gpu->tex, GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetWrap(&gpu->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        gpu->refs = 1;
        gpu->width = static_cast<uint16_t>(width);
        gpu->height = static_cast<uint16_t>(height);
        gpu->format = format;
        gpu->resident = true;
        return gpu;
    }

    void drop_texture(Gpu* gpu) {
        if (cur_gpu == gpu) {
            cur_gpu = nullptr;
        }
        if (gpu->page_key != 0) {
            page_bytes -= gpu->tex.size;
        }
        gpu->resident = false;
        C3D_TexDelete(&gpu->tex);
    }

    // Textures destroyed in this frame or the one before that were drawn in the frame before their end: what is kept of
    // a drawing (Part, MovingPart) may still name them. texture_mutex held.
    struct GoneGpu {
        const Gpu* gpu;
        uint32_t serial;
    };
    std::vector<GoneGpu> gone;

    // texture_mutex held.
    void destroy_gpu(Gpu* gpu) {
        if (serial - gpu->used_serial <= 1) {
            gone.push_back({gpu, serial});
        }
        if (gpu->resident) {
            drop_texture(gpu);
        }
        delete gpu;
    }

    // texture_mutex held.
    void release_gpu(Gpu* gpu) {
        if (gpu == nullptr || --gpu->refs > 0) {
            return;
        }
        if (gpu->page_key != 0) {
            pages.erase(gpu->page_key);
        }
        if (gpu->resident && gpu->used_serial == serial) {
            retired.push_back(gpu);
        } else {
            destroy_gpu(gpu);
        }
    }

    enum class PageIn {
        DONE,
        NO_MEMORY,
        BROKEN
    };

    PageIn page_in(Gpu* gpu) {
        if (gpu->broken || !ready) {
            return PageIn::BROKEN;
        }
        if (!C3D_TexInit(&gpu->tex, gpu->width, gpu->height, gpu->format)) {
            return PageIn::NO_MEMORY;
        }
        if (gpu->bytes != gpu->tex.size || !baked::read_page(*gpu->manifest, gpu->page_index, gpu->tex.data)) {
            std::printf("gfx: baked page %u could not be read\n", static_cast<unsigned>(gpu->page_index));
            C3D_TexDelete(&gpu->tex);
            gpu->broken = true;
            failed++;
            return PageIn::BROKEN;
        }
        C3D_TexSetFilter(&gpu->tex, GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetWrap(&gpu->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        C3D_TexFlush(&gpu->tex);
        page_bytes += gpu->tex.size;
        gpu->resident = true;
        return PageIn::DONE;
    }

    // texture_mutex held, main thread, inside a frame. Pages drawn in this frame stay: the GPU has not read them yet.
    bool page_out_one() {
        Gpu* oldest = nullptr;
        for (const auto& [key, gpu] : pages) {
            if (gpu->resident && gpu->used_serial != serial &&
                (oldest == nullptr || gpu->used_serial < oldest->used_serial)) {
                oldest = gpu;
            }
        }
        if (oldest == nullptr) {
            return false;
        }
        drop_texture(oldest);
        return true;
    }

    bool page_in_for_draw(Gpu* gpu) {
        std::scoped_lock lock(texture_mutex);
        if (gpu->resident) {
            return true; // a loader thread brought it in meanwhile
        }
        const u64 start = svcGetSystemTick();
        int put_out = 0;
        while (page_bytes + gpu->bytes > PAGE_CAP && page_out_one()) {
            put_out++;
        }
        PageIn result = page_in(gpu);
        while (result == PageIn::NO_MEMORY && page_out_one()) {
            put_out++;
            result = page_in(gpu);
        }
        if (result == PageIn::NO_MEMORY && failed.fetch_add(1) < 5) {
            std::printf("gfx: no GPU memory for a %dx%d page (%.1f MB of linear memory free)\n", gpu->width,
                        gpu->height, static_cast<double>(linearSpaceFree()) / 1048576.0);
        }
        if (result != PageIn::DONE) {
            return false;
        }
        const uint32_t count = page_ins_late.fetch_add(1) + 1;
        const double ms = static_cast<double>(svcGetSystemTick() - start) / (SYSCLOCK_ARM11 / 1000.0);
        if (count <= 40 || ms > 100.0) {
            std::printf("gfx: page %u (%dx%d) read at its first draw: %.0f ms, %d put out, %.1f MB of pages in\n",
                        static_cast<unsigned>(gpu->page_index), gpu->width, gpu->height, ms, put_out,
                        static_cast<double>(page_bytes.load()) / 1048576.0);
        }
        return true;
    }

    // 8x8 tiles row by row, pixels inside a tile in Z order, bytes A B G R.
    constexpr uint8_t TILE_X[8] = {0, 1, 4, 5, 16, 17, 20, 21};
    constexpr uint8_t TILE_Y[8] = {0, 2, 8, 10, 32, 34, 40, 42};

    inline u32& texel(C3D_Tex& tex, int x, int y) {
        return static_cast<u32*>(
            tex.data)[((y >> 3) * (tex.width >> 3) + (x >> 3)) * 64 + TILE_X[x & 7] + TILE_Y[y & 7]];
    }

    // Colour multiplied by alpha, packed R << 24 | G << 16 | B << 8 | A. The texture has to be resident.
    u32 read_pixel(Gpu& gpu, int x, int y) {
        if (gpu.format == GPU_RGBA8) {
            return texel(gpu.tex, x, y);
        }
        const u32 colour = etc1::pixel(gpu.tex.data, gpu.tex.width, gpu.format == GPU_ETC1A4, x, y);
        const u32 a = colour & 0xFF;
        const auto times_alpha = [&](int shift) { return ((colour >> shift & 0xFF) * a + 127) / 255; };
        return times_alpha(24) << 24 | times_alpha(16) << 16 | times_alpha(8) << 8 | a;
    }

    int bytes_per_pixel(int format) {
        switch (format) {
        case pixel_format::GRAYSCALE:
            return 1;
        case pixel_format::GRAY_ALPHA:
            return 2;
        case pixel_format::RGB8:
            return 3;
        case pixel_format::RGBA8:
            return 4;
        default:
            return 0;
        }
    }

    inline void premultiplied(const uint8_t* p, int format, float out[4]) {
        switch (format) {
        case pixel_format::GRAYSCALE:
            out[0] = out[1] = out[2] = p[0];
            out[3] = 255.0f;
            break;
        case pixel_format::GRAY_ALPHA: {
            const float a = p[1] * (1.0f / 255.0f);
            out[0] = out[1] = out[2] = p[0] * a;
            out[3] = p[1];
            break;
        }
        case pixel_format::RGB8:
            out[0] = p[0];
            out[1] = p[1];
            out[2] = p[2];
            out[3] = 255.0f;
            break;
        default: {
            const float a = p[3] * (1.0f / 255.0f);
            out[0] = p[0] * a;
            out[1] = p[1] * a;
            out[2] = p[2] * a;
            out[3] = p[3];
            break;
        }
        }
    }

    // An RGBA8 pixel in memory order (R lowest) as two pairs of channels, colour multiplied by alpha: R and B, G and A,
    // each in the lower half of 16 bits. Each comes to (c * a + 127) / 255, whatever c and a.
    struct ChannelPairs {
        u32 rb, ga;
    };
    inline ChannelPairs premultiplied_pairs(u32 pixel) {
        const u32 a = pixel >> 24;
        const auto times_alpha = [a](u32 pair) {
            const u32 t = pair * a + 0x00800080;
            return (t + (t >> 8 & 0x00FF00FF)) >> 8 & 0x00FF00FF;
        };
        return {times_alpha(pixel & 0x00FF00FF), times_alpha((pixel >> 8 & 0xFF) | 0x00FF0000)};
    }
    inline u32 packed(ChannelPairs p) {
        return p.rb << 24 | (p.ga & 0xFF) << 16 | (p.rb >> 8 & 0xFF00) | p.ga >> 16;
    }

    inline u32 average_of_block(const uint8_t* top, const uint8_t* bottom) {
        u32 p[4];
        std::memcpy(p, top, 8);
        std::memcpy(p + 2, bottom, 8);
        if ((p[0] | p[1] | p[2] | p[3]) >> 24 == 0) {
            return 0;
        }
        ChannelPairs sum = premultiplied_pairs(p[0]);
        if (p[0] == p[1] && p[0] == p[2] && p[0] == p[3]) {
            return packed(sum);
        }
        for (int i = 1; i < 4; i++) {
            const ChannelPairs next = premultiplied_pairs(p[i]);
            sum.rb += next.rb;
            sum.ga += next.ga;
        }
        return packed({(sum.rb + 0x00020002) >> 2 & 0x00FF00FF, (sum.ga + 0x00020002) >> 2 & 0x00FF00FF});
    }

    template<int BPP, typename Convert>
    void store_unscaled(C3D_Tex& tex, const uint8_t* pixels, int w, int h, const Convert& convert) {
        for (int y = 0; y < h; y++) {
            u32* line = &texel(tex, 0, y);
            for (int x = 0; x < w; x++, pixels += BPP) {
                line[(x >> 3) * 64 + TILE_X[x & 7]] = convert(pixels);
            }
        }
    }

    // Averages the area each new pixel covers; the last column and row are repeated once for the filter. `ratio`:
    // source pixels per new pixel when fixed, 0 to fit the source to dw x dh.
    void store_scaled(C3D_Tex& tex, const uint8_t* pixels, int w, int h, int format, int dw, int dh,
                      float ratio = 0.0f) {
        const int bpp = bytes_per_pixel(format);
        std::memset(tex.data, 0, tex.size);
        if (bpp == 0) {
            return;
        }
        if (ratio == 2.0f) {
            // Labels (TEXT_SUPERSAMPLE) in integers: the general path below costs several milliseconds a label. Outside
            // the source counts as transparent.
            const auto at = [&](int x, int y, int c) -> u32 {
                if (x >= w || y >= h) {
                    return 0;
                }
                const uint8_t* q = pixels + (static_cast<size_t>(y) * w + x) * bpp;
                switch (format) {
                case pixel_format::GRAYSCALE:
                    return c == 3 ? 255 : q[0];
                case pixel_format::GRAY_ALPHA:
                    return c == 3 ? q[1] : (q[0] * q[1] + 127) / 255;
                case pixel_format::RGB8:
                    return c == 3 ? 255 : q[c];
                default:
                    return c == 3 ? q[3] : (q[c] * q[3] + 127) / 255;
                }
            };
            const int whole_w = format == pixel_format::RGBA8 ? std::min(dw, w / 2) : 0;
            const int whole_h = std::min(dh, h / 2);
            for (int dy = 0; dy < dh; dy++) {
                int dx = 0;
                if (dy < whole_h) {
                    const uint8_t* top = pixels + static_cast<size_t>(dy) * 2 * w * 4;
                    u32* line = &texel(tex, 0, dy);
                    for (; dx < whole_w; dx++, top += 8) {
                        line[(dx >> 3) * 64 + TILE_X[dx & 7]] = average_of_block(top, top + static_cast<size_t>(w) * 4);
                    }
                }
                for (; dx < dw; dx++) {
                    const int x = dx * 2, y = dy * 2;
                    u32 value = 0;
                    for (int c = 0; c < 4; c++) {
                        const u32 total = at(x, y, c) + at(x + 1, y, c) + at(x, y + 1, c) + at(x + 1, y + 1, c);
                        value |= ((total + 2) >> 2) << (24 - 8 * c);
                    }
                    texel(tex, dx, dy) = value;
                }
                if (dw < tex.width) {
                    texel(tex, dw, dy) = texel(tex, dw - 1, dy);
                }
            }
            if (dh < tex.height) {
                for (int dx = 0; dx < std::min<int>(dw + 1, tex.width); dx++) {
                    texel(tex, dx, dh) = texel(tex, dx, dh - 1);
                }
            }
            C3D_TexFlush(&tex);
            return;
        }
        if (w == dw && h == dh && (ratio == 0.0f || ratio == 1.0f)) {
            const auto grey = [](u32 c, u32 a) { return c << 24 | c << 16 | c << 8 | a; };
            switch (format) {
            case pixel_format::GRAYSCALE:
                store_unscaled<1>(tex, pixels, w, h, [&](const uint8_t* p) { return grey(p[0], 255); });
                break;
            case pixel_format::GRAY_ALPHA:
                store_unscaled<2>(tex, pixels, w, h,
                                  [&](const uint8_t* p) { return grey((p[0] * p[1] + 127) / 255, p[1]); });
                break;
            case pixel_format::RGB8:
                store_unscaled<3>(tex, pixels, w, h, [](const uint8_t* p) {
                    return static_cast<u32>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | 255;
                });
                break;
            default:
                store_unscaled<4>(tex, pixels, w, h, [](const uint8_t* p) {
                    u32 pixel;
                    std::memcpy(&pixel, p, sizeof(pixel));
                    return packed(premultiplied_pairs(pixel));
                });
                break;
            }
            for (int y = 0; y < h && w < tex.width; y++) {
                texel(tex, w, y) = texel(tex, w - 1, y);
            }
            for (int x = 0; x < std::min<int>(w + 1, tex.width) && h < tex.height; x++) {
                texel(tex, x, h) = texel(tex, x, h - 1);
            }
            C3D_TexFlush(&tex);
            return;
        }
        const float ratio_x = ratio > 0.0f ? ratio : static_cast<float>(w) / dw;
        const float ratio_y = ratio > 0.0f ? ratio : static_cast<float>(h) / dh;
        std::vector<float> reduced(static_cast<size_t>(dw) * 4);
        std::vector<float> sum(static_cast<size_t>(dw) * 4);
        int reduced_row = -1;
        const bool has_alpha = format == pixel_format::GRAY_ALPHA || format == pixel_format::RGBA8;
        struct Span {
            int first, last;
        };
        std::vector<Span> spans(static_cast<size_t>(dw));
        std::vector<float> weights;
        weights.reserve(static_cast<size_t>(w) + static_cast<size_t>(dw) * 2);
        for (int dx = 0; dx < dw; dx++) {
            const float a = dx * ratio_x, b = (dx + 1) * ratio_x;
            const int first = static_cast<int>(a), last = std::min(static_cast<int>(std::ceil(b)), w);
            spans[static_cast<size_t>(dx)] = {first, last};
            for (int x = first; x < last; x++) {
                weights.push_back(std::min<float>(x + 1, b) - std::max<float>(x, a));
            }
        }
        auto reduce = [&](int y) {
            if (y == reduced_row) {
                return;
            }
            reduced_row = y;
            const uint8_t* row = pixels + static_cast<size_t>(y) * w * bpp;
            const float* next_weight = weights.data();
            u32 converted = 0; // the RGBA8 pixel in `p`: neighbours are often equal. None is 0 where alpha is not
            float p[4] = {};
            for (int dx = 0; dx < dw; dx++) {
                const Span span = spans[static_cast<size_t>(dx)];
                float acc[4] = {};
                for (int x = span.first; x < span.last; x++) {
                    const float weight = *next_weight++;
                    const uint8_t* pixel = row + static_cast<size_t>(x) * bpp;
                    if (has_alpha && pixel[bpp - 1] == 0) {
                        continue;
                    }
                    u32 whole = 0;
                    if (bpp == 4) {
                        std::memcpy(&whole, pixel, 4);
                    }
                    if (whole == 0 || whole != converted) {
                        premultiplied(pixel, format, p);
                        converted = whole;
                    }
                    acc[0] += p[0] * weight;
                    acc[1] += p[1] * weight;
                    acc[2] += p[2] * weight;
                    acc[3] += p[3] * weight;
                }
                float* out = &reduced[static_cast<size_t>(dx) * 4];
                out[0] = acc[0];
                out[1] = acc[1];
                out[2] = acc[2];
                out[3] = acc[3];
            }
        };
        const float norm = 1.0f / (ratio_x * ratio_y);
        for (int dy = 0; dy < dh; dy++) {
            const float a = dy * ratio_y, b = (dy + 1) * ratio_y;
            const int first = static_cast<int>(a), last = std::min(static_cast<int>(std::ceil(b)), h);
            std::fill(sum.begin(), sum.end(), 0.0f);
            for (int y = first; y < last; y++) {
                const float weight = std::min<float>(y + 1, b) - std::max<float>(y, a);
                reduce(y);
                for (size_t i = 0; i < sum.size(); i++) {
                    sum[i] += reduced[i] * weight;
                }
            }
            for (int dx = 0; dx < dw; dx++) {
                const float* p = &sum[static_cast<size_t>(dx) * 4];
                const auto channel = [&](int i) {
                    return static_cast<u32>(std::clamp(p[i] * norm + 0.5f, 0.0f, 255.0f));
                };
                texel(tex, dx, dy) = channel(0) << 24 | channel(1) << 16 | channel(2) << 8 | channel(3);
            }
            if (dw < tex.width) {
                texel(tex, dw, dy) = texel(tex, dw - 1, dy);
            }
        }
        if (dh < tex.height) {
            for (int dx = 0; dx < std::min<int>(dw + 1, tex.width); dx++) {
                texel(tex, dx, dh) = texel(tex, dx, dh - 1);
            }
        }
        C3D_TexFlush(&tex);
    }

    Texture register_slot(Slot slot, int width, int height) {
        uint32_t index;
        if (!free_slots.empty()) {
            index = free_slots.back();
            free_slots.pop_back();
        } else if (slots.size() < MAX_SLOTS) {
            index = static_cast<uint32_t>(slots.size());
            slots.emplace_back();
        } else {
            release_gpu(slot.gpu);
            if (failed.fetch_add(1) < 5) {
                std::printf("gfx: more than %u textures at once\n", static_cast<unsigned>(MAX_SLOTS));
            }
            return {};
        }
        slot.live = true;
        slots[index] = slot;
        texture_live++;
        Texture texture;
        texture.id = index + 1;
        texture.width = width;
        texture.height = height;
        texture.mipmaps = 1;
        texture.format = pixel_format::RGBA8;
        return texture;
    }

    // texture_mutex held.
    Gpu* acquire_page(const baked::Manifest& manifest, uint32_t index) {
        const uint64_t key = baked::page_key(manifest, index);
        if (const auto found = pages.find(key); found != pages.end()) {
            found->second->refs++;
            return found->second;
        }
        const baked::Page& page = baked::page(manifest, index);
        Gpu* gpu = new Gpu;
        gpu->refs = 1;
        gpu->page_key = key;
        gpu->manifest = &manifest;
        gpu->page_index = index;
        gpu->width = page.width;
        gpu->height = page.height;
        gpu->bytes = page.bytes;
        switch (page.format & baked::PAGE_FORMAT_MASK) {
        case baked::PAGE_RGBA8:
            break;
        case baked::PAGE_ETC1:
            gpu->format = GPU_ETC1;
            gpu->straight = true;
            break;
        case baked::PAGE_ETC1A4:
            gpu->format = GPU_ETC1A4;
            gpu->straight = true;
            break;
        default:
            gpu->broken = true;
            break;
        }
        if (gpu->broken || page.width > MAX_TEXTURE || page.height > MAX_TEXTURE) {
            gpu->broken = true;
            failed++;
        }
        pages.emplace(key, gpu);
        // No page is put out here: this may be a loader thread, and the main thread may be drawing.
        if ((page.format & baked::PAGE_LAZY) == 0 && page_bytes + page.bytes <= PAGE_BUDGET) {
            page_in(gpu);
        }
        return gpu;
    }

    Texture make_baked(const baked::Found& found) {
        const baked::Entry& e = *found.entry;
        std::scoped_lock lock(texture_mutex);
        Slot slot;
        slot.scale_x = static_cast<float>(e.full_w) / e.logical_w;
        slot.scale_y = static_cast<float>(e.full_h) / e.logical_h;
        slot.stored_w = e.full_w;
        slot.stored_h = e.full_h;
        if (e.page != baked::NO_PAGE && e.trim_w > 0 && e.trim_h > 0) {
            slot.gpu = acquire_page(*found.manifest, e.page);
        }
        if (slot.gpu != nullptr) {
            slot.trim_x0 = e.trim_x;
            slot.trim_y0 = e.trim_y;
            slot.trim_x1 = e.trim_x + e.trim_w;
            slot.trim_y1 = e.trim_y + e.trim_h;
            slot.page_dx = static_cast<float>(e.page_x) - e.trim_x;
            slot.page_dy = static_cast<float>(e.page_y) - e.trim_y;
            slot.inv_w = 1.0f / slot.gpu->width;
            slot.inv_h = 1.0f / slot.gpu->height;
            const auto outlines = baked::outlines(found);
            slot.outlines = outlines.data();
            slot.outline_count = static_cast<uint16_t>(outlines.size());
        }
        return register_slot(slot, e.logical_w, e.logical_h);
    }

    int stored_size(int logical) {
        return std::clamp(static_cast<int>(std::lround(logical * texture_scale())), 1, MAX_TEXTURE);
    }

    Texture make_model_picture(const Image& image) {
        std::scoped_lock lock(texture_mutex);
        Slot slot;
        slot.model_picture = true;
        slot.stored_w = std::min(power_of_two(image.width), 256);
        slot.stored_h = std::min(power_of_two(image.height), 256);
        slot.scale_x = static_cast<float>(slot.stored_w) / static_cast<float>(image.width);
        slot.scale_y = static_cast<float>(slot.stored_h) / static_cast<float>(image.height);
        slot.gpu = bytes_per_pixel(image.format) != 0 ? make_gpu(slot.stored_w, slot.stored_h) : nullptr;
        if (slot.gpu != nullptr) {
            store_scaled(slot.gpu->tex, static_cast<const uint8_t*>(image.data), image.width, image.height,
                         image.format, slot.stored_w, slot.stored_h, 0.0f);
            C3D_TexSetWrap(&slot.gpu->tex, GPU_REPEAT, GPU_REPEAT);
            slot.trim_x1 = static_cast<float>(slot.stored_w);
            slot.trim_y1 = static_cast<float>(slot.stored_h);
            slot.inv_w = 1.0f / slot.gpu->tex.width;
            slot.inv_h = 1.0f / slot.gpu->tex.height;
        }
        Texture texture = register_slot(slot, image.width, image.height);
        texture.format = image.format;
        return texture;
    }

    // `scale`: the image's pixels per layout pixel. Any thread: the pixels are placed before the renderer hears of the
    // texture, without the lock.
    Texture make_runtime(const Image& image, float scale = 1.0f, int limit = MAX_TEXTURE) {
        int logical_w = std::max(1, static_cast<int>(std::lround(image.width / scale)));
        int logical_h = std::max(1, static_cast<int>(std::lround(image.height / scale)));
        const float screen_scale = texture_scale();
        const int multiple = static_cast<int>(std::lround(scale / screen_scale));
        Slot slot;
        slot.pixel_exact = scale != 1.0f && multiple >= 1 && std::abs(scale - multiple * screen_scale) < 1e-4f &&
                           image.width <= MAX_TEXTURE * multiple && image.height <= MAX_TEXTURE * multiple;
        if (slot.pixel_exact) {
            slot.stored_w = (image.width + multiple - 1) / multiple;
            slot.stored_h = (image.height + multiple - 1) / multiple;
            logical_w = std::max(1, static_cast<int>(std::lround(slot.stored_w / screen_scale)));
            logical_h = std::max(1, static_cast<int>(std::lround(slot.stored_h / screen_scale)));
        } else {
            slot.stored_w = stored_size(logical_w);
            slot.stored_h = stored_size(logical_h);
            if (const int longest = std::max(slot.stored_w, slot.stored_h); longest > limit) {
                slot.stored_w = std::max(1, slot.stored_w * limit / longest);
                slot.stored_h = std::max(1, slot.stored_h * limit / longest);
            }
        }
        slot.scale_x = static_cast<float>(slot.stored_w) / logical_w;
        slot.scale_y = static_cast<float>(slot.stored_h) / logical_h;
        slot.gpu = bytes_per_pixel(image.format) != 0
                       ? make_gpu(power_of_two(slot.stored_w), power_of_two(slot.stored_h))
                       : nullptr;
        if (slot.gpu != nullptr) {
            store_scaled(slot.gpu->tex, static_cast<const uint8_t*>(image.data), image.width, image.height,
                         image.format, slot.stored_w, slot.stored_h,
                         slot.pixel_exact ? static_cast<float>(multiple) : 0.0f);
            slot.trim_x1 = static_cast<float>(slot.stored_w);
            slot.trim_y1 = static_cast<float>(slot.stored_h);
            slot.inv_w = 1.0f / slot.gpu->tex.width;
            slot.inv_h = 1.0f / slot.gpu->tex.height;
        }
        std::scoped_lock lock(texture_mutex);
        Texture texture = register_slot(slot, logical_w, logical_h);
        texture.format = image.format;
        return texture;
    }

    struct Hsv {
        float h, s, v;
    };

    Hsv rgb_to_hsv(float r, float g, float b) {
        const float high = std::max({r, g, b}), low = std::min({r, g, b});
        const float d = high - low;
        float h = 0.0f;
        if (d > 0.0f) {
            if (high == r) {
                h = (g - b) / d + (g < b ? 6.0f : 0.0f);
            } else if (high == g) {
                h = (b - r) / d + 2.0f;
            } else {
                h = (r - g) / d + 4.0f;
            }
            h /= 6.0f;
        }
        return {h, high > 0.0f ? d / high : 0.0f, high};
    }

    void hsv_to_rgb(Hsv c, float out[3]) {
        const float k[3] = {1.0f, 2.0f / 3.0f, 1.0f / 3.0f};
        for (int i = 0; i < 3; i++) {
            float whole;
            const float p = std::abs(std::modf(c.h + k[i], &whole) * 6.0f - 3.0f);
            out[i] = c.v * (1.0f + (std::clamp(p - 1.0f, 0.0f, 1.0f) - 1.0f) * c.s);
        }
    }

    uint32_t colour_key(const float c[3]) {
        const auto byte = [](float v) { return static_cast<uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
        return byte(c[0]) << 16 | byte(c[1]) << 8 | byte(c[2]);
    }

    // texture_mutex held.
    void forget_recoloured(uint32_t slot_index) {
        for (auto it = recoloured.begin(); it != recoloured.end();) {
            if (it->first >> 48 == slot_index) {
                release_gpu(it->second.slot.gpu);
                it = recoloured.erase(it);
            } else {
                ++it;
            }
        }
    }

    const Slot* recoloured_slot(uint32_t slot_index, const Slot& source, const ShaderInfo& shader) {
        const uint64_t key = static_cast<uint64_t>(slot_index) << 48 |
                             static_cast<uint64_t>(colour_key(shader.source)) << 24 | colour_key(shader.target);
        {
            std::scoped_lock lock(texture_mutex);
            if (const auto found = recoloured.find(key); found != recoloured.end()) {
                found->second.used_serial = serial;
                return &found->second.slot;
            }
        }
        // The copy is made from the picture's own pixels, which have to be in memory for it.
        if (!source.gpu->resident && !page_in_for_draw(source.gpu)) {
            return nullptr;
        }
        std::scoped_lock lock(texture_mutex);
        if (recoloured.size() >= MAX_RECOLOURED) {
            auto oldest = recoloured.end();
            for (auto it = recoloured.begin(); it != recoloured.end(); ++it) {
                if (oldest == recoloured.end() || it->second.used_serial < oldest->second.used_serial) {
                    oldest = it;
                }
            }
            release_gpu(oldest->second.slot.gpu);
            recoloured.erase(oldest);
        }
        const int x0 = static_cast<int>(source.trim_x0), y0 = static_cast<int>(source.trim_y0);
        const int w = static_cast<int>(source.trim_x1) - x0, h = static_cast<int>(source.trim_y1) - y0;
        if (w <= 0 || h <= 0) {
            return nullptr;
        }
        Gpu* copy = make_gpu(power_of_two(w + 1), power_of_two(h + 1));
        if (copy == nullptr) {
            return nullptr;
        }
        std::memset(copy->tex.data, 0, copy->tex.size);
        const Hsv from = rgb_to_hsv(shader.source[0], shader.source[1], shader.source[2]);
        const Hsv to = rgb_to_hsv(shader.target[0], shader.target[1], shader.target[2]);
        const float hue_shift = to.h - from.h;
        const float saturation_scale = from.s > 0.0f ? to.s / from.s : 1.0f;
        const float value_scale = from.v > 0.0f ? to.v / from.v : 1.0f;
        const int px = x0 + static_cast<int>(source.page_dx), py = y0 + static_cast<int>(source.page_dy);
        // The way through HSV costs hundreds of cycles and colours repeat. 0 marks an empty place: a pixel with alpha 0
        // never gets that far.
        u32 seen[256] = {}, became[256];
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                const u32 in = read_pixel(*source.gpu, px + x, py + y);
                const u32 a = in & 0xFF;
                if (a == 0) {
                    continue;
                }
                const u32 place = (in * 2654435761u) >> 24;
                if (seen[place] == in) {
                    texel(copy->tex, x, y) = became[place];
                    continue;
                }
                // Stored colour is multiplied by alpha; the shader works on the colour itself.
                const float unit = 1.0f / static_cast<float>(a);
                Hsv c = rgb_to_hsv(std::min(1.0f, static_cast<float>(in >> 24) * unit),
                                   std::min(1.0f, static_cast<float>(in >> 16 & 0xFF) * unit),
                                   std::min(1.0f, static_cast<float>(in >> 8 & 0xFF) * unit));
                float whole;
                c.h = std::modf(c.h + hue_shift + 1.0f, &whole);
                c.s = std::clamp(c.s * saturation_scale, 0.0f, 1.0f);
                c.v = std::clamp(c.v * value_scale, 0.0f, 1.0f);
                float rgb[3];
                hsv_to_rgb(c, rgb);
                const auto channel = [&](float v) { return static_cast<u32>(v * static_cast<float>(a) + 0.5f); };
                const u32 out = channel(rgb[0]) << 24 | channel(rgb[1]) << 16 | channel(rgb[2]) << 8 | a;
                texel(copy->tex, x, y) = out;
                seen[place] = in;
                became[place] = out;
            }
            texel(copy->tex, w, y) = texel(copy->tex, w - 1, y);
        }
        for (int x = 0; x <= w; x++) {
            texel(copy->tex, x, h) = texel(copy->tex, x, h - 1);
        }
        C3D_TexFlush(&copy->tex);
        Recoloured& made = recoloured[key];
        made.used_serial = serial;
        made.slot = source;
        made.slot.gpu = copy;
        made.slot.page_dx = static_cast<float>(-x0);
        made.slot.page_dy = static_cast<float>(-y0);
        made.slot.inv_w = 1.0f / copy->width;
        made.slot.inv_h = 1.0f / copy->height;
        return &made.slot;
    }

    const Slot* slot_of(unsigned id) {
        if (id == 0 || id > slots.size()) {
            return nullptr;
        }
        const Slot& slot = slots[id - 1];
        return slot.live ? &slot : nullptr;
    }

    struct Placed {
        float w, h, x, y;
    };

    // A picture that moved since the last frame is not put on whole pixels in that direction: a slowly scrolling note
    // would step 1, 1, 0, 1 ... pixels and shake.
    struct Spots {
        std::vector<Placed> now, last;
        uint32_t now_serial = 0, last_serial = 0;
    };
    std::vector<Spots> spots; // by texture slot, main thread only
    // The background's pictures are drawn every second frame only.
    constexpr uint32_t HISTORY = 2;

    struct Moved {
        float x, y;
    };
    constexpr float STILL = 0.01f;

    // For a draw with no earlier draw of its own texture (a note's picture alternates on the beat): still where one of
    // the same size was at the same place. Snapping those for one frame made notes jump.
    std::vector<Placed> placed_now, placed_last;
    uint32_t placed_serial = 0;

    Spots& spots_of(uint32_t slot_index) {
        if (placed_serial != serial) {
            if (placed_serial + 1 == serial) {
                std::swap(placed_last, placed_now);
            } else {
                placed_last.clear();
            }
            placed_now.clear();
            placed_serial = serial;
        }
        if (slot_index >= spots.size()) {
            spots.resize(slot_index + 1);
        }
        Spots& seen = spots[slot_index];
        if (seen.now_serial != serial) {
            if (serial - seen.now_serial <= HISTORY) {
                std::swap(seen.last, seen.now);
                seen.last_serial = seen.now_serial;
            } else {
                seen.last.clear();
            }
            seen.now.clear();
            seen.now_serial = serial;
        }
        return seen;
    }

    void note_place(Spots& seen, Vec2 at, float w, float h) {
        seen.now.push_back({w, h, at.x, at.y});
        placed_now.push_back({w, h, at.x, at.y});
    }

    Moved moved_since_last_frame(const Spots& seen, Vec2 at, float w, float h) {
        const auto same_size = [&](const Placed& p) { return std::abs(p.w - w) < 0.5f && std::abs(p.h - h) < 0.5f; };
        if (serial - seen.last_serial > HISTORY || seen.last.empty()) {
            constexpr float FAR = 1e6f;
            Moved moved{FAR, FAR};
            for (const Placed& p : placed_last) {
                if (same_size(p)) {
                    moved.x = std::min(moved.x, std::abs(p.x - at.x));
                    moved.y = std::min(moved.y, std::abs(p.y - at.y));
                }
            }
            return moved;
        }
        // The nearest draw of the same texture is this one's own; pairing by order breaks whenever a note comes or
        // goes. The same size goes first: bar lines share the notes' texture.
        const Placed* before = nullptr;
        float best = 0.0f;
        bool best_same = false;
        for (const Placed& candidate : seen.last) {
            const bool same = same_size(candidate);
            const float distance = std::abs(candidate.x - at.x) + std::abs(candidate.y - at.y);
            if (before == nullptr || (same && !best_same) || (same == best_same && distance < best)) {
                before = &candidate;
                best = distance;
                best_same = same;
            }
        }
        return {std::abs(before->x - at.x), std::abs(before->y - at.y)};
    }

    bool drawing() {
        return in_frame && discard == 0;
    }

    // citro3d alone starts the GPU when the frame ends; starting earlier lets it draw while the CPU prepares the rest.
    gxCmdQueue_s* gpu_queue = nullptr;
    // Six were used up in the middle of a vs. AI frame with a balloon.
    constexpr int PARTS_MAX = 12;
    constexpr uint32_t FIRST_PART_BATCHES = 2;
    constexpr uint32_t PART_BATCHES = 8;
    constexpr uint32_t PART_BATCHES_AHEAD = 16;
    int parts = 0;
    uint32_t part_batches = 0;
    int flushed_vertices = 0;

    // citro3d swaps the screen's buffers whenever its queue runs empty and a swap is due, and marks the swap as due
    // only after it has queued the copy to the screen. With the GPU already running, the queue can run empty before the
    // mark (the frame would miss its vblank) or between the mark and the copy (an unfinished picture would be shown).
    // So the commands of C3D_FrameEnd are held until it has returned, and an empty queue counts only once the frame's
    // last command is done.
    constexpr int NOT_ENDED = -1;
    void (*citro3d_queue_empty)(gxCmdQueue_s*) = nullptr;
    std::atomic<int> frame_commands{NOT_ENDED}; // of the frame, known once it has ended
    std::atomic<bool> gpu_done{true};           // the frame's last command is done and the swap is asked for
    gxCmdEntry_s held_entries[8];               // the last commands and a copy for each screen: three at most
    gxCmdQueue_s held{};                        // never run: libctru only collects commands in it while it is bound

    // Written by libctru's interrupt thread when a frame's picture is complete (__wrap_gfxScreenSwapBuffers); the
    // screen takes it at the next vblank.
    std::atomic<u32> swap_vblank{~0u}; // citro3d's count of vblanks then
    std::atomic<u32> swap_tick{0};     // the clock's low half: a 32-bit atomic, and only differences count

    // Single frames in the song lists take longer than a refresh. There the game finishes one picture ahead, at the
    // cost of one refresh of input delay. Other screens keep the short way.
    struct TopScreen {
        static bool pending() { return gspIsPresentPending(GSP_SCREEN_TOP); }
        static bool present(void* buffer, unsigned pair);
    };
    PictureQueue<TopScreen> ahead{TopScreen{}};
    bool ahead_allowed = true;
    bool ahead_wanted = false;
    u8* top_buffers[3] = {};
    // The last request for the top screen, libctru's or ours: what is on it once no request is open. Written by the
    // interrupt thread, or by the main thread while that has nothing to ask for.
    const void* top_requested = nullptr;
    unsigned top_requested_pair = 0;
    unsigned top_front_pair = 0; // the registers of the buffer libctru takes to be on the screen
    LightEvent vblank_event;
    std::atomic<u32> last_vblank_tick{0}; // the clock's low half
    void (*citro3d_vblank)(void*) = nullptr;

    void on_vblank(void* data) {
        citro3d_vblank(data);
        last_vblank_tick.store(static_cast<u32>(svcGetSystemTick()), std::memory_order_relaxed);
        if (ahead.running()) {
            ahead.vblank();
        }
        LightEvent_Signal(&vblank_event);
    }

    void queue_empty(gxCmdQueue_s* queue) {
        if (queue->lastEntry == frame_commands.load(std::memory_order_acquire)) {
            citro3d_queue_empty(queue);
            if (ahead.running()) {
                if (ahead.gpu_done()) {
                    swap_tick.store(static_cast<u32>(svcGetSystemTick()), std::memory_order_relaxed);
                }
                ahead.advance();
            }
            gpu_done.store(true, std::memory_order_release);
        }
    }

    // Looks again at every vblank. False after a tenth of a second without an answer.
    template<typename Ready>
    bool wait_for_screen(Ready is_ready) {
        const u64 start = svcGetSystemTick();
        while (!is_ready()) {
            const s64 left = SYSCLOCK_ARM11 / 10 - static_cast<s64>(svcGetSystemTick() - start);
            if (left <= 0) {
                return false;
            }
            LightEvent_WaitTimeout(&vblank_event, left * 1000 / (SYSCLOCK_ARM11 / 1'000'000));
        }
        return true;
    }

    // False, and nothing has changed, if the screen does not answer.
    bool start_ahead() {
        if (!wait_for_screen([] { return !TopScreen::pending(); })) {
            return false;
        }
        const auto on_screen = std::ranges::find(top_buffers, top_requested);
        if (on_screen == std::end(top_buffers)) {
            return false;
        }
        const auto shown = on_screen - top_buffers;
        top_front_pair = top_requested_pair;
        ahead.start(top_buffers[shown], top_buffers[(shown + 1) % 3], top_buffers[(shown + 2) % 3], top_front_pair);
        return true;
    }

    // And back. libctru draws into its back buffer next and shows that with the other pair of registers: the screen
    // must not be showing it, and must be on the pair libctru takes for the front. If it is not, it is asked once more
    // for the picture it shows. False if the screen does not answer; then nothing may be copied to libctru's buffer
    // yet.
    bool leave_ahead() {
        if (!wait_for_screen([] { return ahead.all_shown() && !TopScreen::pending(); })) {
            return false;
        }
        if (top_requested == gfxGetFramebuffer(GFX_TOP, GFX_LEFT, nullptr, nullptr)) {
            __real_gfxScreenSwapBuffers(GFX_TOP, false);
            top_front_pair = top_requested_pair;
        } else if (top_requested_pair != top_front_pair) {
            TopScreen::present(const_cast<void*>(top_requested), top_front_pair);
        }
        if (!wait_for_screen([] { return !TopScreen::pending(); })) {
            return false;
        }
        ahead.stop();
        return true;
    }

    bool wants_ahead() {
        static std::string screen;
        static bool song_list = false;
        if (screen != global_data.current_screen) {
            screen = global_data.current_screen;
            static constexpr std::string_view SONG_LISTS[] = {"SONG_SELECT", "SONG_SELECT_2P", "PRACTICE_SELECT",
                                                              "AI_SELECT",   "BATTLE_SELECT",  "ONLINE_SELECT"};
            song_list = std::ranges::find(SONG_LISTS, screen) != std::end(SONG_LISTS);
        }
        return song_list && ahead_allowed;
    }

    // libctru ends the program when a queue is full, and citro3d's holds 32: a vs. AI frame with a balloon has about 24
    // (each drawing of a character takes up to five: two clears and three hand-overs). C3D_Init allocates the entries
    // with malloc and C3D_Fini frees them. Only while the queue is empty and nothing runs.
    constexpr u16 QUEUE_ENTRIES = 64;
    constexpr u16 QUEUE_SPARE = 24; // kept for what cannot wait: characters, clears and the frame's end
    void enlarge_queue() {
        if (void* more = std::realloc(gpu_queue->entries, QUEUE_ENTRIES * sizeof(gxCmdEntry_s)); more != nullptr) {
            gpu_queue->entries = static_cast<gxCmdEntry_s*>(more);
            gpu_queue->maxEntries = QUEUE_ENTRIES;
        }
    }
    bool queue_has_room() {
        return gpu_queue->numEntries + QUEUE_SPARE < gpu_queue->maxEntries;
    }

    void end_frame(u8* into) {
        held.entries = held_entries;
        held.maxEntries = std::size(held_entries);
        gxCmdQueueClear(&held);
        __real_GX_BindQueue(&held);
        C3D_FrameEnd(GX_CMDLIST_FLUSH); // the commands only: everything else is written back where it is filled
        if (into != nullptr) {
            constexpr u32 SIZE = GX_BUFFER_DIM(SCREEN_HEIGHT, SCREEN_WIDTH);
            GX_DisplayTransfer(static_cast<u32*>(top_target->frameBuf.colorBuf), SIZE, reinterpret_cast<u32*>(into),
                               SIZE, TOP_TRANSFER);
            ahead.give();
        }
        __real_GX_BindQueue(gpu_queue);
        gpu_done.store(held.numEntries == 0, std::memory_order_relaxed);
        frame_commands.store(gpu_queue->numEntries + held.numEntries, std::memory_order_release);
        for (int i = 0; i < held.numEntries; i++) {
            gxCmdQueueAdd(gpu_queue, &held.entries[i]);
        }
        gxCmdQueueRun(gpu_queue);
    }

    // libctru calls a queue finished just before it calls queue_empty; citro3d clears the queue once it is finished.
    void wait_for_gpu() {
        gxCmdQueueWait(gpu_queue, -1);
        for (int i = 0; !gpu_done.load(std::memory_order_acquire); i++) {
            if (i == 2000) {
                std::printf("gfx: the GPU's end of the frame went unnoticed\n");
                if (ahead.running()) {
                    ahead.gpu_done();
                }
                break;
            }
            svcSleepThread(20'000);
        }
    }

    void write_back_vertices() {
        if (vertex_count > flushed_vertices) {
            GSPGPU_FlushDataCache(vertices + flushed_vertices,
                                  static_cast<u32>(vertex_count - flushed_vertices) * sizeof(Vertex));
            flushed_vertices = vertex_count;
        }
    }

    // Only between batches. Textures and meshes are written back from the cache where they are filled. The queue is
    // never stopped here: libctru loses count of the commands under way.
    void hand_over_part() {
        const uint32_t wanted = parts == 0 ? FIRST_PART_BATCHES : ahead_wanted ? PART_BATCHES_AHEAD : PART_BATCHES;
        if (parts >= PARTS_MAX || !queue_has_room() || frame.batches - part_batches < wanted) {
            return;
        }
        write_back_vertices();
        C3D_FrameSplit(GX_CMDLIST_FLUSH);
        gxCmdQueueRun(gpu_queue);
        parts++;
        part_batches = frame.batches;
    }

    // Everything asked for so far, before something that the queue would otherwise put ahead of it (a clear).
    void hand_over_now() {
        write_back_vertices();
        C3D_FrameSplit(GX_CMDLIST_FLUSH);
        gxCmdQueueRun(gpu_queue);
        part_batches = frame.batches;
    }

    // What was drawn between begin_part and end_part, as the GPU got it. Shown again, a part costs a copy of its
    // vertices instead of the script's work.
    struct Part {
        struct Step {
            Gpu* gpu;
            int blend;
            Scissor scissor;
            int count;
        };
        std::vector<Step> steps;
        std::vector<Vertex> vertices;
        uint32_t drawn_serial = 0;
        float camera[6] = {};
    };
    constexpr unsigned PARTS_KEPT = 6;
    Part kept_parts[PARTS_KEPT];
    Part* recording = nullptr;
    int recording_start = 0;
    bool recording_whole = false;

    struct Rgba {
        uint8_t r, g, b, a;
        bool operator==(const Rgba&) const = default;
    };

    // Keeps the pictures with their places before rounding. Shown again, they move to this frame's place and are
    // rounded by the rules of a fresh drawing.
    struct MovingPart {
        struct Source {
            float left, right, top, bottom;
            float page_dx, page_dy, inv_w, inv_h;
            bool bottom_up;
        };
        struct Picture {
            Gpu* gpu;
            uint32_t slot;
            int blend;
            float x0, x1, y0, y1;
            float stored_w, stored_h;
            Source source;
            Rgba colour;
            bool pixel_exact;
            bool label;
            float label_x, label_y;
        };
        std::vector<Picture> pictures;
        uint32_t what = 0;
        uint32_t seen_serial = 0;
        uint32_t drawn_serial = 0;
        float x = 0, y = 0;
        float fade = 0;
        uint8_t opacity = 0;
        bool one_fade = false;
        float camera[6] = {};
        int blend = 0;
        Scissor scissor;
        int shown_pictures = 0; // that were on the screen
    };
    constexpr uint32_t BESIDE_FRAMES = 4;
    constexpr size_t MOVING_PARTS = 18;
    MovingPart moving_parts[MOVING_PARTS];
    MovingPart* moving = nullptr;
    std::optional<Vec2> label_place;

    // Each frame records half of the moving parts; those are shown again in the next, which draws the others.
    struct Turns {
        uint32_t serial = 0;
        int parts = 0, parts_before = 0;
        int recorded = 0;
    };
    Turns turns;

    void not_movable() {
        if (moving != nullptr) {
            recording_whole = false;
        }
    }

    // The touch drum stands still but for the moments it is tapped. Drawn and copied every frame it cost the GPU about
    // 1.4 to 2.4 ms (the loading screen's GPU time with and without it), at the very end of the frame, where nothing
    // else can overlap it. So what the game draws there is only noted down (flush) and compared with what the screen
    // shows; end_second_screen draws it when it differs. A screen that gets no new picture keeps its last one.
    struct BottomPicture {
        struct Step {
            Gpu* gpu;
            uint32_t pixels_id;
            int blend;
            Scissor scissor;
            int count;
            bool operator==(const Step&) const = default;
        };
        std::vector<Step> steps;
        std::vector<Vertex> vertices;
    };
    BottomPicture bottom_shown, bottom_new;
    // Both of the screen's buffers get every picture: the screenshots read the one that is not on display.
    constexpr int BOTTOM_BUFFERS = 2;
    int bottom_copies = 0;      // buffers that hold bottom_shown
    bool bottom_noting = false; // flush notes down instead of drawing
    bool bottom_drawn = false;
    bool bottom_whole = false;             // all of it noted down first, so that bottom_shown describes it
    int bottom_start = 0;                  // of `vertices`
    std::atomic<bool> bottom_stale{false}; // the system had the screen
    aptHookCookie bottom_apt_cookie;

    void flush() {
        if (vertex_count > batch_start && bottom_noting) {
            bottom_new.steps.push_back(
                {cur_gpu, cur_gpu->pixels_id, cur_blend, cur_scissor, vertex_count - batch_start});
            batch_start = vertex_count;
            return;
        }
        if (vertex_count > batch_start) {
            if (recording != nullptr) {
                recording->steps.push_back({cur_gpu, cur_blend, cur_scissor, vertex_count - batch_start});
            }
            C3D_DrawArrays(GPU_TRIANGLES, batch_start, vertex_count - batch_start);
            frame.batches++;
            batch_start = vertex_count;
            hand_over_part();
        }
    }

    // Pages that hold the colour itself are multiplied by their own alpha first. Call only between batches.
    void set_colour_mode(bool straight) {
        C3D_TexEnv* first = C3D_GetTexEnv(0);
        C3D_TexEnvInit(first);
        C3D_TexEnv* second = C3D_GetTexEnv(1);
        C3D_TexEnvInit(second);
        if (straight) {
            C3D_TexEnvSrc(first, C3D_RGB, GPU_TEXTURE0, GPU_TEXTURE0, GPU_PRIMARY_COLOR);
            C3D_TexEnvOpRgb(first, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR);
            C3D_TexEnvFunc(first, C3D_RGB, GPU_MODULATE);
            C3D_TexEnvSrc(first, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
            C3D_TexEnvFunc(first, C3D_Alpha, GPU_MODULATE);
            C3D_TexEnvSrc(second, C3D_RGB, GPU_PREVIOUS, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
            C3D_TexEnvFunc(second, C3D_RGB, GPU_MODULATE);
        } else {
            C3D_TexEnvSrc(first, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
            C3D_TexEnvFunc(first, C3D_Both, GPU_MODULATE);
        }
        cur_straight = straight;
    }

    bool use(Gpu* gpu) {
        if (!gpu->resident.load(std::memory_order_acquire) && !page_in_for_draw(gpu)) {
            return false;
        }
        if (gpu != cur_gpu) {
            flush();
            cur_gpu = gpu;
            C3D_TexBind(0, &gpu->tex);
            if (gpu->straight != cur_straight) {
                set_colour_mode(gpu->straight);
            }
        }
        gpu->used_serial = serial;
        return true;
    }

    Vertex* reserve(int count) {
        if (vertex_count + count > MAX_VERTICES) {
            recording_whole = false;
            return nullptr;
        }
        if (on_texture != nullptr) {
            on_texture->gpu->drawn.add(0.0f, 0.0f, 1e6f, 1e6f); // 2D drawing: not looked at closer
        }
        Vertex* out = vertices + vertex_count;
        vertex_count += count;
        return out;
    }

    Rgba pack(Color c) {
        if (!premultiply_tint || c.a == 255) {
            return {c.r, c.g, c.b, c.a};
        }
        const unsigned a = c.a;
        return {static_cast<uint8_t>((c.r * a + 127) / 255), static_cast<uint8_t>((c.g * a + 127) / 255),
                static_cast<uint8_t>((c.b * a + 127) / 255), c.a};
    }

    bool invisible(Color c) {
        return c.a == 0 && premultiply_tint;
    }

    Vec2 to_screen(Vec2 p) {
        return {cam_a * p.x + cam_c * p.y + cam_tx, cam_b * p.x + cam_d * p.y + cam_ty};
    }

    bool axis_aligned() {
        return cam_b == 0.0f && cam_c == 0.0f;
    }

    bool off_screen(Vec2 a, Vec2 b, Vec2 c, Vec2 d) {
        return std::max({a.x, b.x, c.x, d.x}) < 0.0f || std::min({a.x, b.x, c.x, d.x}) > target_w ||
               std::max({a.y, b.y, c.y, d.y}) < 0.0f || std::min({a.y, b.y, c.y, d.y}) > target_h;
    }

    void push_quad(Vec2 tl, Vec2 bl, Vec2 br, Vec2 tr, Vec2 uv_tl, Vec2 uv_bl, Vec2 uv_br, Vec2 uv_tr, Rgba c) {
        Vertex* out = reserve(6);
        if (out == nullptr) {
            return;
        }
        const Vertex a{tl.x, tl.y, uv_tl.x, uv_tl.y, c.r, c.g, c.b, c.a};
        const Vertex b{bl.x, bl.y, uv_bl.x, uv_bl.y, c.r, c.g, c.b, c.a};
        const Vertex d{br.x, br.y, uv_br.x, uv_br.y, c.r, c.g, c.b, c.a};
        const Vertex e{tr.x, tr.y, uv_tr.x, uv_tr.y, c.r, c.g, c.b, c.a};
        out[0] = a;
        out[1] = b;
        out[2] = d;
        out[3] = a;
        out[4] = d;
        out[5] = e;
    }

    const baked::Outline* outline_of(const Slot& slot, const Rect& src) {
        const baked::Outline* const end = slot.outlines + slot.outline_count;
        const auto before = [&](const baked::Outline& o) {
            return o.y + 1 <= src.y || (o.y <= src.y && o.x + 1 <= src.x);
        };
        for (const baked::Outline* o = std::partition_point(slot.outlines, end, before);
             o != end && o->y <= src.y && o->x <= src.x; o++) {
            if (src.x + src.width <= o->x + o->w && src.x + src.width >= o->x + o->w - 1 &&
                src.y + src.height <= o->y + o->h && src.y + src.height >= o->y + o->h - 1) {
                return o;
            }
        }
        return nullptr;
    }

    // A quad without what lies outside of `corners`: `count` places in it, as shares of its size, in order round a
    // convex shape. False: not drawn, for want of an area.
    bool push_part_of_quad(Vec2 tl, Vec2 bl, Vec2 tr, Vec2 uv_tl, Vec2 uv_br, const Vec2* corners, int count, Rgba c) {
        // The GPU puts corners on sixteenths of a pixel. The quad's go there first, and the place in the picture of the
        // others is taken from where they come to be, or the picture would shift by as much.
        const auto on_grid = [](Vec2 at) {
            const auto nearest = [](float value) { // std::round is a call on this CPU
                return static_cast<float>(static_cast<int>(value * 16.0f + (value < 0.0f ? -0.5f : 0.5f))) / 16.0f;
            };
            return Vec2{nearest(at.x), nearest(at.y)};
        };
        tl = on_grid(tl);
        bl = on_grid(bl);
        tr = on_grid(tr);
        const Vec2 across{tr.x - tl.x, tr.y - tl.y}, down{bl.x - tl.x, bl.y - tl.y};
        const float area = across.x * down.y - across.y * down.x;
        if (std::abs(area) < 1.0f) {
            return false;
        }
        Vertex* out = reserve((count - 2) * 3);
        if (out == nullptr) {
            return true;
        }
        const float per_area = 1.0f / area;
        Vertex first{}, last{};
        for (int i = 0; i < count; i++) {
            const Vec2 at = on_grid({tl.x + across.x * corners[i].x + down.x * corners[i].y,
                                     tl.y + across.y * corners[i].x + down.y * corners[i].y});
            const float dx = at.x - tl.x, dy = at.y - tl.y;
            const float s = (dx * down.y - dy * down.x) * per_area, t = (dy * across.x - dx * across.y) * per_area;
            const Vertex vertex{
                at.x, at.y, uv_tl.x + (uv_br.x - uv_tl.x) * s, uv_tl.y + (uv_br.y - uv_tl.y) * t, c.r, c.g, c.b, c.a};
            if (i == 0) {
                first = vertex;
            } else if (i > 1) {
                *out++ = first;
                *out++ = last;
                *out++ = vertex;
            }
            last = vertex;
        }
        return true;
    }

    struct Pieces {
        Vec2 at[baked::MOST_PIECES][std::size(baked::Outline{}.at)];
        int corners[baked::MOST_PIECES];
        int count = 0;
        void mirror(bool x, bool y) {
            for (int i = 0; i < count && (x || y); i++) {
                for (int j = 0; j < corners[i]; j++) {
                    Vec2& corner = at[i][j];
                    corner = {x ? 1.0f - corner.x : corner.x, y ? 1.0f - corner.y : corner.y};
                }
            }
        }
    };

    // Drawing the empty part of a quad costs the GPU as much as the rest. `from` and `to` are in stored pixels, `src`
    // in the skin's; tl, bl and tr are on the screen.
    Pieces pieces_of(const Slot& slot, const Rect& src, Vec2 from, Vec2 to, Vec2 tl, Vec2 bl, Vec2 tr) {
        Pieces pieces;
        const Vec2 size{to.x - from.x, to.y - from.y}, per_size{1.0f / size.x, 1.0f / size.y};
        const auto share = [&](float u, float v) {
            return Vec2{std::clamp((u - from.x) * per_size.x, 0.0f, 1.0f),
                        std::clamp((v - from.y) * per_size.y, 0.0f, 1.0f)};
        };
        if (slot.bottom_up) {
            const auto& drawn = slot.gpu->drawn;
            const Vec2 low = share(drawn.x0, drawn.y0), high = share(drawn.x1, drawn.y1);
            if (low.x < high.x && low.y < high.y && (high.x - low.x) * (high.y - low.y) < 0.9f) {
                pieces.count = 1;
                pieces.corners[0] = 4;
                pieces.at[0][0] = low;
                pieces.at[0][1] = {low.x, high.y};
                pieces.at[0][2] = high;
                pieces.at[0][3] = {high.x, low.y};
            }
            return pieces;
        }
        if (slot.outline_count == 0) {
            return pieces;
        }
        // Not for pictures drawn far smaller or larger than they are stored: there the outline's margin for filtering
        // would not do, or the ends are taken from further inside.
        const auto near_its_size = [](Vec2 a, Vec2 b, float stored) {
            const float x = b.x - a.x, y = b.y - a.y, square = (x * x + y * y) / (stored * stored);
            return square >= 0.5f * 0.5f && square <= 4.0f * 4.0f;
        };
        const baked::Outline* o =
            near_its_size(tl, tr, size.x) && near_its_size(tl, bl, size.y) ? outline_of(slot, src) : nullptr;
        if (o == nullptr) {
            return pieces;
        }
        const baked::Outline &first = *o, *const end = slot.outlines + slot.outline_count;
        const float x0 = std::max(o->x * slot.scale_x, slot.trim_x0);
        const float y0 = std::max(o->y * slot.scale_y, slot.trim_y0);
        const float step_x = (std::min((o->x + o->w) * slot.scale_x, slot.trim_x1) - x0) / 255.0f;
        const float step_y = (std::min((o->y + o->h) * slot.scale_y, slot.trim_y1) - y0) / 255.0f;
        for (; o != end && pieces.count < baked::MOST_PIECES && o->x == first.x && o->y == first.y && o->w == first.w &&
               o->h == first.h;
             o++) {
            for (int i = 0; i < o->corners; i++) {
                pieces.at[pieces.count][i] =
                    share(x0 + static_cast<float>(o->at[i][0]) * step_x, y0 + static_cast<float>(o->at[i][1]) * step_y);
            }
            pieces.corners[pieces.count++] = o->corners;
        }
        return pieces;
    }

    void push_triangle(Vec2 a, Vec2 b, Vec2 c, Rgba colour) {
        Vertex* out = reserve(3);
        if (out == nullptr) {
            return;
        }
        const Vec2 points[3] = {to_screen(a), to_screen(b), to_screen(c)};
        for (int i = 0; i < 3; i++) {
            out[i] = {points[i].x, points[i].y, 0.5f, 0.5f, colour.r, colour.g, colour.b, colour.a};
        }
    }

    // On a screen this small a line of the skin can be thinner than a pixel and fall between two of them.
    // Anything flat keeps at least one whole pixel.
    void widen(float& low, float& high) {
        if (high - low < 1.0f) {
            low = std::floor((low + high) * 0.5f);
            high = low + 1.0f;
        }
    }

    // One that stands still goes on whole pixels: the game's picture starts 7.5 pixels down, and small text turns grey
    // between pixels. Each edge is rounded by itself, so pictures that touch keep touching.
    void to_pixels(float& low, float& high, float moved, float stored, bool pixel_exact) {
        if (moved <= STILL && std::abs((high - low) - stored) <= 1.0f) {
            low = std::round(low);
            high = pixel_exact ? low + stored : std::round(high);
        }
        widen(low, high);
    }

    // A picture stretched many times over (a drumroll's body, a few pixels made hundreds long) is sampled between the
    // middles of its first and last whole pixel. Filtered, an end pixel mixes with the empty one beside it, and the one
    // the picture's edge falls into was mixed with it when the picture was made smaller; stretched, that is a long
    // fade. The body went dark before its tail, which is not stretched (a "vignette" on the console).
    void inside_ends(float& from, float& to, float drawn) {
        if (!(drawn > 4.0f * std::abs(to - from))) {
            return;
        }
        const float low = std::ceil(std::min(from, to)) + 0.5f, high = std::floor(std::max(from, to)) - 0.5f;
        if (high > low) {
            const bool forward = to > from;
            from = forward ? low : high;
            to = forward ? high : low;
        }
    }

    struct TexturePlace {
        Vec2 tl, br;
    };
    TexturePlace texture_place(MovingPart::Source from, float width, float height) {
        if (!from.bottom_up) {
            inside_ends(from.left, from.right, width);
            inside_ends(from.top, from.bottom, height);
        }
        // Stored pixel -> texture coordinate; the GPU's v runs up from the last row.
        return {{(from.left + from.page_dx) * from.inv_w, 1.0f - (from.top + from.page_dy) * from.inv_h},
                {(from.right + from.page_dx) * from.inv_w, 1.0f - (from.bottom + from.page_dy) * from.inv_h}};
    }

    // A place that was moved differs from a fresh one by the floats' last digits. True where that could decide what
    // to_pixels does.
    constexpr float UNSURE = 0.002f; // the difference is below 0.0002
    bool unsure(float low, float high, float moved, float stored, bool pixel_exact) {
        const auto near = [](float value, float limit) { return std::abs(value - limit) < UNSURE; };
        const auto near_half = [&](float value) { return near(value - std::floor(value), 0.5f); };
        const float size = high - low;
        if (moved <= STILL) {
            if (near(std::abs(size - stored), 1.0f)) {
                return true;
            }
            if (std::abs(size - stored) <= 1.0f) {
                return near_half(low) || (!pixel_exact && near_half(high));
            }
        }
        return near(size, 1.0f) || (size < 1.0f && near_half((low + high) * 0.5f + 0.5f));
    }

    void fill_rect(Rect r, Color colour) {
        if (!drawing() || invisible(colour) || r.width == 0.0f || r.height == 0.0f) {
            return;
        }
        if (r.width < 0) {
            r.x += r.width;
            r.width = -r.width;
        }
        if (r.height < 0) {
            r.y += r.height;
            r.height = -r.height;
        }
        Vec2 tl = to_screen({r.x, r.y}), bl = to_screen({r.x, r.y + r.height});
        Vec2 br = to_screen({r.x + r.width, r.y + r.height}), tr = to_screen({r.x + r.width, r.y});
        if (off_screen(tl, bl, br, tr)) {
            not_movable();
            return;
        }
        if (axis_aligned()) {
            float x0 = std::min(tl.x, tr.x), x1 = std::max(tl.x, tr.x);
            float y0 = std::min(tl.y, bl.y), y1 = std::max(tl.y, bl.y);
            widen(x0, x1);
            widen(y0, y1);
            tl = {x0, y0};
            bl = {x0, y1};
            br = {x1, y1};
            tr = {x1, y0};
        }
        use(white);
        const Vec2 uv{0.5f, 0.5f};
        push_quad(tl, bl, br, tr, uv, uv, uv, uv, pack(colour));
    }

    void push_line(Vec2 from, Vec2 to, Color colour) {
        if (!drawing() || invisible(colour)) {
            return;
        }
        Vec2 a = to_screen(from), b = to_screen(to);
        float dx = b.x - a.x, dy = b.y - a.y;
        const float length = std::sqrt(dx * dx + dy * dy);
        if (length < 0.001f) {
            dx = 1.0f;
            dy = 0.0f;
        } else {
            dx /= length;
            dy /= length;
        }
        a = {a.x - dx * 0.5f, a.y - dy * 0.5f};
        b = {b.x + dx * 0.5f, b.y + dy * 0.5f};
        const Vec2 n{-dy * 0.5f, dx * 0.5f};
        use(white);
        const Vec2 uv{0.5f, 0.5f};
        push_quad({a.x - n.x, a.y - n.y}, {a.x + n.x, a.y + n.y}, {b.x + n.x, b.y + n.y}, {b.x - n.x, b.y - n.y}, uv,
                  uv, uv, uv, pack(colour));
    }

    // raylib's automatic segment count for a quarter circle of `radius`
    int corner_segments(int segments, float radius) {
        if (segments >= 1) {
            return segments;
        }
        const float th = std::acos(2 * std::pow(1 - 0.5f / radius, 2.0f) - 1);
        const int s = static_cast<int>(std::ceil((2 * std::numbers::pi_v<float> / th) / 4.0f));
        return s > 0 ? s : 4;
    }

    // Annulus sector (inner may be 0) around `center` from `start_deg`, 90 degrees.
    void corner(Vec2 center, float inner, float outer, float start_deg, int segments, Rgba c) {
        const float step = 90.0f / static_cast<float>(segments);
        for (int i = 0; i < segments; i++) {
            const float a0 = (start_deg + step * i) * DEG2RAD, a1 = (start_deg + step * (i + 1)) * DEG2RAD;
            const Vec2 o0{center.x + std::cos(a0) * outer, center.y + std::sin(a0) * outer};
            const Vec2 o1{center.x + std::cos(a1) * outer, center.y + std::sin(a1) * outer};
            const Vec2 i0{center.x + std::cos(a0) * inner, center.y + std::sin(a0) * inner};
            const Vec2 i1{center.x + std::cos(a1) * inner, center.y + std::sin(a1) * inner};
            push_triangle(i0, o1, o0, c);
            if (inner > 0.0f) {
                push_triangle(i0, i1, o1, c);
            }
        }
    }

    void apply_blend(int mode) {
        premultiply_tint = true;
        switch (mode) {
        case blend_mode::ADDITIVE:
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ONE);
            break;
        case BLEND_MULTIPLIED:
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_DST_COLOR, GPU_ONE_MINUS_SRC_ALPHA, GPU_ZERO, GPU_ONE);
            break;
        case BLEND_ADD_COLORS:
            premultiply_tint = false;
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ONE);
            break;
        case BLEND_SUBTRACT_COLORS:
            premultiply_tint = false;
            C3D_AlphaBlend(GPU_BLEND_SUBTRACT, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ZERO, GPU_ONE);
            break;
        case BLEND_ALPHA_PREMULTIPLY:
            premultiply_tint = false;
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE,
                           GPU_ONE_MINUS_SRC_ALPHA);
            break;
        default: // alpha, and the game's separate-alpha mode: the same thing once colour carries its alpha
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE,
                           GPU_ONE_MINUS_SRC_ALPHA);
            break;
        }
    }

    void set_blend(int mode) {
        if (mode != cur_blend) {
            flush();
            cur_blend = mode;
            apply_blend(mode);
        }
    }

    Scissor bottom_saved_scissor;

    void apply_scissor();

    void draw_noted_bottom() {
        flush();
        bottom_noting = false;
        bottom_drawn = bottom_whole = true;
        // The clear is a command of its own in the queue: it runs before the drawing below, which is handed over later.
        C3D_RenderTargetClear(bottom_target, C3D_CLEAR_COLOR, 0x000000FF, 0);
        C3D_FrameDrawOn(bottom_target);
        C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, projection_location, &bottom_projection);
        const int blend = cur_blend;
        const Scissor scissor = cur_scissor;
        int start = bottom_start;
        for (const BottomPicture::Step& step : bottom_new.steps) {
            C3D_TexBind(0, &step.gpu->tex);
            if (step.gpu->straight != cur_straight) {
                set_colour_mode(step.gpu->straight);
            }
            apply_blend(step.blend);
            cur_scissor = step.scissor;
            apply_scissor();
            C3D_DrawArrays(GPU_TRIANGLES, start, step.count);
            frame.batches++;
            start += step.count;
        }
        cur_gpu = nullptr; // whatever comes next binds its own texture
        cur_blend = blend;
        apply_blend(blend);
        cur_scissor = scissor;
        apply_scissor();
    }

    // Running ahead, two frames can end between two vblanks. The second one's picture would go to the buffer that is
    // still on the screen: it waits until the first has been taken. (Once the frame before is done, no request is
    // added.)
    bool bottom_free() {
        return !ahead.running() || !gspIsPresentPending(GSP_SCREEN_BOTTOM);
    }

    void bottom_at_once() {
        if (bottom_noting) {
            draw_noted_bottom();
            bottom_whole = false;
        }
    }

    void apt_event(APT_HookType event, void*) {
        if (event == APTHOOK_ONRESTORE || event == APTHOOK_ONWAKEUP) {
            bottom_stale.store(true, std::memory_order_relaxed);
        }
    }

    // Hands the bottom screen to the drum (a render target copied to it every frame) or back to the log
    // (libctru's console writes into the screen's memory itself, in another pixel format, single-buffered).
    void switch_bottom(bool drum) {
        if (drum) {
            gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
            gfxSetDoubleBuffering(GFX_BOTTOM, true);
            C3D_RenderTargetSetOutput(bottom_target, GFX_BOTTOM, GFX_LEFT, TOP_TRANSFER);
        } else {
            C3D_RenderTargetDetachOutput(bottom_target);
        }
        bottom_drum = drum;
        bottom_copies = 0;
        overlay::bottom_changed(drum);
    }

    void apply_scissor() {
        if (!cur_scissor.on || on_texture != nullptr) {

            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
            return;
        }
        // The frame buffer is the screen turned a quarter: its x runs up the screen, its y from right to left.
        const int x0 = cur_scissor.x, x1 = cur_scissor.x + cur_scissor.w;
        const int y0 = cur_scissor.y, y1 = cur_scissor.y + cur_scissor.h;
        C3D_SetScissor(GPU_SCISSOR_NORMAL, target_h - y1, target_w - x1, target_h - y0, target_w - x0);
    }

    bool load_program(const unsigned char* bytes, size_t size, std::vector<u32>& words, DVLB_s*& binary,
                      shaderProgram_s& program, Program3D& out) {
        words.resize((size + 3) / 4); // the shader's bytes are read as words, and stay in use
        std::memcpy(words.data(), bytes, size);
        binary = DVLB_ParseFile(words.data(), static_cast<u32>(size));
        if (binary == nullptr) {
            return false;
        }
        shaderProgramInit(&program);
        shaderProgramSetVsh(&program, &binary->DVLE[0]);
        out.program = &program;
        out.projection = shaderInstanceGetUniformLocation(program.vertexShader, "projection");
        out.modelview = shaderInstanceGetUniformLocation(program.vertexShader, "modelview");
        out.uvmap = shaderInstanceGetUniformLocation(program.vertexShader, "uvmap");
        out.outline = shaderInstanceGetUniformLocation(program.vertexShader, "outline");
        return true;
    }

    void use_2d_pipeline();

    bool gpu_init() {
        top_buffers[0] = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, nullptr, nullptr);
        gfxSetDoubleBuffering(GFX_TOP, false); // so that the next line gives the other one
        top_buffers[1] = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, nullptr, nullptr);
        gfxSetDoubleBuffering(GFX_TOP, true);
        top_buffers[2] = top_buffers[0] + SCREEN_WIDTH * SCREEN_HEIGHT * 3;
        LightEvent_Init(&vblank_event, RESET_ONESHOT); // before citro3d asks for the vblanks
        if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) {
            std::printf("gfx: the GPU could not be set up\n");
            return false;
        }
        enlarge_queue();
        aptHook(&bottom_apt_cookie, apt_event, nullptr);
        citro3d_queue_empty = gpu_queue->callback;
        gxCmdQueueSetCallback(gpu_queue, queue_empty, nullptr);
        top_target = C3D_RenderTargetCreate(SCREEN_HEIGHT, SCREEN_WIDTH, GPU_RB_RGBA8, GPU_RB_DEPTH16);
        vertices = static_cast<Vertex*>(linearAlloc(sizeof(Vertex) * MAX_VERTICES));
        if (top_target == nullptr || vertices == nullptr) {
            std::printf("gfx: no memory for the screen or the vertex buffer\n");
            return false;
        }
        C3D_RenderTargetSetOutput(top_target, GFX_TOP, GFX_LEFT, TOP_TRANSFER);
        bottom_target = C3D_RenderTargetCreate(SCREEN_HEIGHT, BOTTOM_WIDTH, GPU_RB_RGBA8, -1);
        if (bottom_target == nullptr) {
            std::printf("gfx: no memory for the bottom screen; it stays black\n");
            bottom_drum_wanted = false;
        }
        Mtx_OrthoTilt(&bottom_projection, 0.0f, BOTTOM_WIDTH, SCREEN_HEIGHT, 0.0f, 0.0f, 1.0f, true);

        Program3D sprites;
        if (!load_program(sprite_shbin_data, sprite_shbin_data_size, shader_words, shader_binary, shader_program,
                          sprites)) {
            std::printf("gfx: the vertex shader could not be read\n");
            return false;
        }
        projection_location = sprites.projection;
        chara_ready =
            load_program(chara_shbin_data, chara_shbin_data_size, chara_words, chara_binary, chara_program, chara_3d) &&
            load_program(outline_shbin_data, outline_shbin_data_size, outline_words, outline_binary, outline_program,
                         outline_3d);

        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
        C3D_CullFace(GPU_CULL_NONE);
        Mtx_OrthoTilt(&projection, 0.0f, SCREEN_WIDTH, SCREEN_HEIGHT, 0.0f, 0.0f, 1.0f, true);
        use_2d_pipeline();
        apply_blend(cur_blend);

        slots.reserve(MAX_SLOTS);
        ready = true;
        white = make_gpu(MIN_TEXTURE, MIN_TEXTURE);
        if (white == nullptr) {
            ready = false;
            return false;
        }
        std::memset(white->tex.data, 0xFF, white->tex.size);
        C3D_TexFlush(&white->tex);
        return true;
    }

} // namespace

namespace gfx_citro3d {

    void set_song_list_ahead(bool on) {
        ahead_allowed = on;
    }

    const void* top_picture() {
        return ahead.running() ? ahead.last_done() : gfxGetFramebuffer(GFX_TOP, GFX_LEFT, nullptr, nullptr);
    }

} // namespace gfx_citro3d

SDL_Window* main_window() {
    static char stand_in;
    return reinterpret_cast<SDL_Window*>(&stand_in);
}

void set_window_flags(unsigned) {}
void set_renderer_preference(const char*) {}

std::vector<std::string> available_renderers() {
    return {};
}
void quiet_raylib_log() {}
void init_window(int, int, const char*) {
    // Events and timers only: the port has no SDL video or audio driver, and the game starts the joystick itself.
    SDL_Init(SDL_INIT_EVENTS);
    gpu_init();
}
void close_window() {
    if (ready) {
        ready = false;
        aptUnhook(&bottom_apt_cookie);
        C3D_Fini();
    }
    SDL_Quit();
}
namespace {
    uint64_t close_tick = 0;
} // namespace

uint64_t gfx_citro3d::close_seen() {
    return close_tick;
}

bool window_should_close() {
    if (!aptMainLoop()) {
        close_tick = close_tick != 0 ? close_tick : svcGetSystemTick();
        http_connection::game_closes();
        return true;
    }
    keyboard::show_if_asked();
    return false;
}
void poll_window_events() {
    // Input reaches the game through platform_poll_input; SDL's queue only needs draining.
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
    }
}
void disable_exit_key() {}
void toggle_fullscreen() {}
void toggle_borderless_windowed() {}
bool is_window_fullscreen() {
    return true;
}
void set_window_size(int, int) {}
int get_screen_width() {
    return SCREEN_WIDTH;
}
int get_screen_height() {
    return SCREEN_HEIGHT;
}
int get_render_width() {
    return target_w;
}
int get_render_height() {
    return target_h;
}
int get_monitor_refresh_rate() {
    return 60;
}

namespace {
    // A frame that is not shown is still rendered, but not copied to the screen. False when no frame was open.
    bool finish_frame(bool show) {
        if (!in_frame) {
            return false;
        }
        u8* const into = show && ahead.running() ? static_cast<u8*>(ahead.next_buffer()) : nullptr;
        const bool top_by_citro3d = show && into == nullptr;
        const bool show_bottom = show && bottom_free();
        if (!top_by_citro3d) {
            C3D_RenderTargetDetachOutput(top_target);
        }
        if (!show_bottom && bottom_drum) {
            C3D_RenderTargetDetachOutput(bottom_target);
        }
        end_frame(into);
        if (!targets_to_delete.empty()) {
            wait_for_gpu(); // citro3d clears the queue before it deletes a target
            delete_targets();
        }
        if (!top_by_citro3d) {
            C3D_RenderTargetSetOutput(top_target, GFX_TOP, GFX_LEFT, TOP_TRANSFER);
        }
        if (!show_bottom && bottom_drum) {
            C3D_RenderTargetSetOutput(bottom_target, GFX_BOTTOM, GFX_LEFT, TOP_TRANSFER);
        }
        if (bottom_drawn) {
            bottom_copies = show_bottom && bottom_whole ? bottom_copies + 1 : 0;
            bottom_drawn = false;
        }
        in_frame = false;
        return true;
    }
} // namespace

namespace {
    constexpr double REFRESH_MS = 1000.0 / 59.831;
    u64 vblank_tick = 0;
    u64 submit_tick = 0;
    u64 submit_vblank_tick = 0;
    u32 frame_vblank = 0;
    u32 submit_vblank = 0;
    bool submit_ahead = false;
    double collector_ms = 0.0;
    u64 screen_line_tick = 0;

    bool screen_line_due() {
        const u64 now = svcGetSystemTick();
        if (now - screen_line_tick < SYSCLOCK_ARM11 || !overlay::watched()) {
            return false;
        }
        screen_line_tick = now;
        return true;
    }

    double ms_between(u64 from, u64 to) {
        return static_cast<double>(to - from) * 1000.0 / SYSCLOCK_ARM11;
    }
} // namespace

void begin_drawing() {
    if (!ready) {
        return;
    }
    // The game ends a frame without swapping when it changes screens: that frame has nothing of the old
    // screen and nothing of the new one yet. The last real frame stays up while the new screen loads.
    if (finish_frame(false)) {
        lua_pacing::frame_dropped();
    }
    wait_for_gpu(); // the frame before
    if (!C3D_FrameBegin(0)) {
        return;
    }
    in_frame = true;
    frame_commands.store(NOT_ENDED, std::memory_order_release); // the GPU is idle here
    for (MeshGpu& mesh : meshes_to_free) {
        linearFree(mesh.vertices);
        linearFree(mesh.spare);
        linearFree(mesh.indices);
    }
    meshes_to_free.clear();
    for (void* memory : vram_to_free) {
        vramFree(memory);
    }
    vram_to_free.clear();
    if (bottom_drum != bottom_drum_wanted) {
        switch_bottom(bottom_drum_wanted);
    }
    {
        std::scoped_lock lock(texture_mutex);
        serial++;
        for (Gpu* gpu : retired) {
            destroy_gpu(gpu);
        }
        retired.clear();
        std::erase_if(gone, [](const GoneGpu& it) { return it.serial + 1 < serial; });
    }
    if (submit_tick != 0 && submit_tick - submit_vblank_tick < SYSCLOCK_ARM11) {
        const auto start = static_cast<u32>(submit_vblank_tick), end = swap_tick.load(std::memory_order_relaxed);
        frame.ready_ms =
            static_cast<float>(static_cast<double>(static_cast<s32>(end - start)) * 1000.0 / SYSCLOCK_ARM11);
        if (!submit_ahead && swap_vblank.load(std::memory_order_acquire) != submit_vblank) {
            if (screen_line_due()) {
                std::printf(
                    "display: frame shown late: complete %.1f ms after the vblank it started at, handed over at "
                    "%.1f ms\n",
                    static_cast<double>(frame.ready_ms), ms_between(submit_vblank_tick, submit_tick));
            }
        }
    }
    submit_tick = 0;
    ahead_wanted = wants_ahead();
    C3D_RenderTargetClear(top_target, C3D_CLEAR_COLOR, clear_colour, 0);
    C3D_FrameDrawOn(top_target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, projection_location, &projection);
    vertex_count = batch_start = 0;
    flushed_vertices = 0;
    parts = 0;
    part_batches = frame.batches;
    cur_gpu = nullptr;
    cur_scissor = {};
    discard = 0;
}

void end_drawing() {
    if (in_frame) {
        flush();
        // The GPU reads the vertices from memory, not from the CPU's cache, once the frame is handed over.
        write_back_vertices();
    }
    frame = {};
    overlay::frame_end();
}

namespace {
    void swap_ahead() {
        // No room only if the screen has not answered for a tenth of a second (wait_for_screen).
        const bool room = ahead.room();
        const bool open = finish_frame(room);
        if (open && room) {
            submit_tick = svcGetSystemTick();
            submit_vblank_tick = vblank_tick;
            submit_ahead = true;
        }
        if (svcGetSystemTick() - vblank_tick >= SYSCLOCK_ARM11) {
            lua_pacing::frame_end(overlay::frame_elapsed_ms());
        } else {
            // Behind, with no picture in reserve yet, every millisecond is the next frame's.
            const auto since_vblank =
                static_cast<u32>(svcGetSystemTick()) - last_vblank_tick.load(std::memory_order_relaxed);
            lua_pacing::frame_end(static_cast<double>(since_vblank) * 1000.0 / SYSCLOCK_ARM11, ahead.room());
        }
        if (open) {
            wait_for_screen([] { return ahead.room(); });
        } else {
            wait_for_screen([before = C3D_FrameCounter(0)] { return C3D_FrameCounter(0) != before; });
        }
        const u64 now = svcGetSystemTick();
        if (const uint32_t repeats = ahead.take_repeats(); repeats > 0 && now - vblank_tick < SYSCLOCK_ARM11) {
            if (submit_tick != 0 && screen_line_due()) {
                std::printf("display: %u vblank(s) without a new picture: the frame was handed over after %.1f ms\n",
                            static_cast<unsigned>(repeats), ms_between(vblank_tick, submit_tick));
            }
        }
        vblank_tick = now;
        frame_vblank = C3D_FrameCounter(0);
        overlay::frame_started();
    }
} // namespace

void swap_screen_buffer() {
    if (ahead_wanted && (ahead.running() || start_ahead())) {
        swap_ahead();
        return;
    }
    // The frame before was complete too late for its vblank and waits for the next one: the screen still shows the
    // buffer this frame would be copied into, which tears. This frame is then not shown; the game's loop and clock go
    // on as if it had been.
    const bool screen_free =
        (!ahead.running() || leave_ahead()) && swap_vblank.load(std::memory_order_acquire) != C3D_FrameCounter(0);
    if (finish_frame(screen_free) && screen_free) {
        submit_tick = svcGetSystemTick();
        submit_vblank_tick = vblank_tick;
        submit_vblank = frame_vblank;
        submit_ahead = false;
    }
    const u64 collector_start = svcGetSystemTick();
    lua_pacing::frame_end(overlay::frame_elapsed_ms());
    collector_ms = ms_between(collector_start, svcGetSystemTick());
    gspWaitForVBlank();
    const u64 now = svcGetSystemTick();
    if (vblank_tick != 0 && submit_tick != 0) {
        const double gap_ms = ms_between(vblank_tick, now);
        if (gap_ms > REFRESH_MS * 1.5 && gap_ms < 1000.0) {
            const auto missed = static_cast<uint32_t>(gap_ms / REFRESH_MS + 0.5) - 1;
            if (screen_line_due()) {
                std::printf("display: %u vblank(s) slept through: %.1f ms between vblanks, handed over at %.1f ms, "
                            "collector %.1f ms\n",
                            static_cast<unsigned>(missed), gap_ms, ms_between(vblank_tick, submit_tick), collector_ms);
            }
        }
    }
    vblank_tick = now;
    frame_vblank = C3D_FrameCounter(0);
    overlay::frame_started();
}

extern "C" {
bool __real_gspPresentBuffer(unsigned screen, unsigned pair, const void* left, const void* right, u32 stride, u32 mode);
void __real_gspSetEventCallback(GSPGPU_Event id, ThreadFunc callback, void* data, bool once);
bool __wrap_gspPresentBuffer(unsigned screen, unsigned pair, const void* left, const void* right, u32 stride,
                             u32 mode) {
    if (screen == GSP_SCREEN_TOP) {
        top_requested = left;
        top_requested_pair = pair;
    }
    return __real_gspPresentBuffer(screen, pair, left, right, stride, mode);
}
void __wrap_gspSetEventCallback(GSPGPU_Event id, ThreadFunc callback, void* data, bool once) {
    if (id == GSPGPU_EVENT_VBlank0 && callback != nullptr) {
        citro3d_vblank = callback;
        callback = on_vblank;
    }
    __real_gspSetEventCallback(id, callback, data, once);
}
void __wrap_GX_BindQueue(gxCmdQueue_s* queue) {
    gpu_queue = queue; // citro3d's own, which it does not hand out
    __real_GX_BindQueue(queue);
}
void __wrap_gfxScreenSwapBuffers(gfxScreen_t screen, bool stereo) {
    __real_gfxScreenSwapBuffers(screen, stereo);
    if (screen == GFX_TOP) {
        swap_tick.store(static_cast<u32>(svcGetSystemTick()), std::memory_order_relaxed);
        swap_vblank.store(C3D_FrameCounter(0), std::memory_order_release);
    }
}
}

// As libctru asks for a picture of 400 x 240 in 24 bits (gfxPresentFramebuffer).
bool TopScreen::present(void* buffer, unsigned pair) {
    return __wrap_gspPresentBuffer(GSP_SCREEN_TOP, pair, buffer, buffer, SCREEN_HEIGHT * 3,
                                   GSP_BGR8_OES | BIT(6) | BIT(8));
}

bool begin_second_screen() {
    if (!ready || !in_frame || !bottom_drum || on_bottom || discard > 0) {
        return false;
    }
    flush();
    recording_whole = false;
    on_bottom = true;
    bottom_noting = true;
    bottom_start = vertex_count;
    bottom_new.steps.clear();
    target_w = BOTTOM_WIDTH;
    target_h = SCREEN_HEIGHT;
    bottom_saved_scissor = cur_scissor;
    cur_scissor = {};
    apply_scissor();
    end_mode_2d();
    return true;
}

void end_second_screen() {
    if (!on_bottom) {
        return;
    }
    flush();
    if (bottom_noting) {
        const size_t count = static_cast<size_t>(vertex_count - bottom_start);
        if (bottom_stale.exchange(false, std::memory_order_relaxed)) {
            bottom_copies = 0;
        }
        const bool same = bottom_new.steps == bottom_shown.steps && count == bottom_shown.vertices.size() &&
                          (count == 0 || std::memcmp(vertices + bottom_start, bottom_shown.vertices.data(),
                                                     count * sizeof(Vertex)) == 0);
        if (!same) {
            bottom_copies = 0;
            bottom_shown.vertices.assign(vertices + bottom_start, vertices + vertex_count);
        }
        if (bottom_copies < BOTTOM_BUFFERS && bottom_free()) {
            draw_noted_bottom();
            bottom_shown.steps = bottom_new.steps;
        } else {
            vertex_count = batch_start = bottom_start; // on the screen already, or left to the next frame
            bottom_noting = false;
        }
    }
    on_bottom = false;
    C3D_FrameDrawOn(top_target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, projection_location, &projection);
    target_w = SCREEN_WIDTH;
    target_h = SCREEN_HEIGHT;
    cur_scissor = bottom_saved_scissor;
    apply_scissor();
}

namespace {
    std::array<float, 6> camera_now() {
        return {cam_a, cam_b, cam_c, cam_d, cam_tx, cam_ty};
    }

    // texture_mutex held. False: the texture is gone, or a page that was put out. Otherwise it lasts until the end of
    // the frame, whoever unloads it.
    bool hold_texture(Gpu* gpu) {
        if (std::ranges::contains(gone, gpu, &GoneGpu::gpu) || !gpu->resident) {
            return false;
        }
        gpu->used_serial = serial;
        return true;
    }

    // Drawn afresh whenever the frame's picture could differ in anything but the script's own drawing.
    bool show_part_again(const Part& part) {
        if (part.drawn_serial + 1 != serial || !std::ranges::equal(camera_now(), part.camera) ||
            vertex_count + static_cast<int>(part.vertices.size()) > MAX_VERTICES) {
            return false;
        }
        {
            std::unique_lock lock(texture_mutex, std::try_to_lock); // a loader may hold it for long
            if (!lock || !std::ranges::all_of(part.steps, hold_texture, &Part::Step::gpu)) {
                return false;
            }
        }
        const int blend = cur_blend;
        const Scissor scissor = cur_scissor;
        const auto use_scissor = [](const Scissor& wanted) {
            if (!(wanted == cur_scissor)) {
                flush();
                cur_scissor = wanted;
                apply_scissor();
            }
        };
        const Vertex* from = part.vertices.data();
        for (const Part::Step& step : part.steps) {
            set_blend(step.blend);
            use_scissor(step.scissor);
            if (use(step.gpu)) {
                std::memcpy(static_cast<void*>(reserve(step.count)), from, step.count * sizeof(Vertex));
            }
            from += step.count;
        }
        set_blend(blend);
        use_scissor(scissor);
        return true;
    }

    // Also drawn afresh where the last digits of a place decide between two pixels.
    bool show_moved(MovingPart& part, float x, float y, float fade, uint8_t opacity) {
        const bool was_beside = part.shown_pictures == 0 && !part.pictures.empty();
        const uint32_t age = serial - part.drawn_serial;
        if (age > (was_beside ? BESIDE_FRAMES : 1) || !std::ranges::equal(camera_now(), part.camera) ||
            part.blend != cur_blend || !(part.scissor == cur_scissor) ||
            vertex_count + 6 * static_cast<int>(part.pictures.size()) > MAX_VERTICES) {
            return false;
        }
        const bool faded = fade != part.fade;
        if (faded && (!part.one_fade || opacity == 0)) {
            return false;
        }
        const Vec2 shift{x - part.x, y - part.y};
        const bool shifted = shift.x != 0.0f || shift.y != 0.0f;
        struct Place {
            float x0, x1, y0, y1; // before rounding
            float left = x0, right = x1, top = y0, bottom = y1;
            bool visible = false;
        };
        static std::vector<Place> places; // main thread only
        places.clear();
        bool any_visible = false;
        for (const MovingPart::Picture& picture : part.pictures) {
            Vec2 by = shift;
            if (picture.label && shifted) {
                const float to_x = picture.label_x + shift.x, to_y = picture.label_y + shift.y;
                const auto tie = [](float v) { return std::abs(v - std::floor(v) - 0.5f) < UNSURE; };
                if ((shift.x != 0.0f && tie(to_x)) || (shift.y != 0.0f && tie(to_y))) {
                    return false;
                }
                by = {std::round(to_x) - std::round(picture.label_x), std::round(to_y) - std::round(picture.label_y)};
            }
            by = {cam_a * by.x, cam_d * by.y}; // the camera is not turned: else nothing was kept
            Place place{picture.x0 + by.x, picture.x1 + by.x, picture.y0 + by.y, picture.y1 + by.y};
            const Moved moved = moved_since_last_frame(spots_of(picture.slot), {place.x0, place.y0},
                                                       picture.x1 - picture.x0, picture.y1 - picture.y0);
            if (std::abs(moved.x - STILL) < UNSURE || std::abs(moved.y - STILL) < UNSURE ||
                (by.x != 0.0f && unsure(place.x0, place.x1, moved.x, picture.stored_w, picture.pixel_exact)) ||
                (by.y != 0.0f && unsure(place.y0, place.y1, moved.y, picture.stored_h, picture.pixel_exact))) {
                return false;
            }
            to_pixels(place.left, place.right, moved.x, picture.stored_w, picture.pixel_exact);
            to_pixels(place.top, place.bottom, moved.y, picture.stored_h, picture.pixel_exact);
            // inside_ends compares with the size, which rounding changes.
            const auto ends_unsure = [](float from, float to, float drawn) {
                return std::abs(drawn - 4.0f * std::abs(to - from)) < UNSURE;
            };
            const MovingPart::Source& source = picture.source;
            if ((by.x != 0.0f && ends_unsure(source.left, source.right, place.right - place.left)) ||
                (by.y != 0.0f && ends_unsure(source.top, source.bottom, place.bottom - place.top))) {
                return false;
            }
            // off_screen compares with the ends of the screen, where a picture may come to a stop exactly.
            const auto at_end = [](float low, float high, float end) {
                return std::abs(high) < UNSURE || std::abs(low - end) < UNSURE;
            };
            if ((by.x != 0.0f && at_end(place.left, place.right, target_w)) ||
                (by.y != 0.0f && at_end(place.top, place.bottom, target_h))) {
                return false;
            }
            place.visible = !off_screen({place.left, place.top}, {place.left, place.bottom},
                                        {place.right, place.bottom}, {place.right, place.top});
            if (place.visible && (picture.gpu == nullptr || age > 1)) {
                return false;
            }
            any_visible = any_visible || place.visible;
            places.push_back(place);
        }
        {
            std::unique_lock lock(texture_mutex, std::try_to_lock);
            if (!lock) {
                return false;
            }
            for (size_t i = 0; i < places.size(); i++) {
                if (places[i].visible && !hold_texture(part.pictures[i].gpu)) {
                    return false;
                }
            }
        }
        for (size_t i = 0; i < places.size(); i++) {
            const MovingPart::Picture& picture = part.pictures[i];
            const Place& place = places[i];
            note_place(spots_of(picture.slot), {place.x0, place.y0}, picture.x1 - picture.x0, picture.y1 - picture.y0);
            if (!place.visible) {
                continue;
            }
            set_blend(picture.blend);
            use(picture.gpu);
            const auto [uv_tl, uv_br] =
                texture_place(picture.source, place.right - place.left, place.bottom - place.top);
            push_quad({place.left, place.top}, {place.left, place.bottom}, {place.right, place.bottom},
                      {place.right, place.top}, uv_tl, {uv_tl.x, uv_br.y}, uv_br, {uv_br.x, uv_tl.y},
                      faded ? Rgba{opacity, opacity, opacity, opacity} : picture.colour);
        }
        set_blend(part.blend);
        if (any_visible || !was_beside) {
            part.drawn_serial = 0; // once only
        }
        return true;
    }

    bool may_keep() {
        return drawing() && recording == nullptr && moving == nullptr && on_texture == nullptr && !on_bottom && !in_3d;
    }
} // namespace

float gfx_citro3d::texture_scale() {
    return std::min(static_cast<float>(SCREEN_WIDTH) / static_cast<float>(std::max(::tex.screen_width, 1)),
                    static_cast<float>(SCREEN_HEIGHT) / static_cast<float>(std::max(::tex.screen_height, 1)));
}

bool gfx_citro3d::begin_part(unsigned id) {
    if (!may_keep() || id >= PARTS_KEPT) {
        return true;
    }
    Part& part = kept_parts[id];
    if (part.drawn_serial != 0 && show_part_again(part)) {
        part.drawn_serial = 0;
        return false;
    }
    // Parts whose turns fall on the same frames change places: an even number is drawn afresh on even frames.
    flush();
    part.steps.clear();
    part.vertices.clear();
    part.drawn_serial = 0;
    std::ranges::copy(camera_now(), part.camera);
    recording = &part;
    recording_start = vertex_count;
    recording_whole = (serial + id) % 2 == 0;
    return true;
}

bool gfx_citro3d::begin_moving_part(uint32_t what, float x, float y, float fade) {
    if (!may_keep()) {
        return true;
    }
    if (turns.serial != serial) {
        turns = {serial, 0, turns.serial + 1 == serial ? turns.parts : 0, 0};
    }
    turns.parts++;
    MovingPart* part = std::ranges::find(moving_parts, what, &MovingPart::what);
    if (part == std::ranges::end(moving_parts)) {
        part = std::ranges::find_if(moving_parts, [](const MovingPart& it) { return it.seen_serial + 1 < serial; });
        if (part == std::ranges::end(moving_parts)) {
            return true;
        }
        part->what = what;
        part->drawn_serial = 0;
    }
    part->seen_serial = serial;
    const uint8_t opacity = ::fade(Color::WHITE, fade).a;
    if (part->drawn_serial != 0 && show_moved(*part, x, y, fade, opacity)) {
        turns.parts -= part->drawn_serial != 0 ? 1 : 0;
        return false;
    }
    part->drawn_serial = 0;
    // The smaller half is recorded in the frames that draw part 0 (the background) afresh. A part beyond that changes
    // sides.
    const int half =
        turns.parts_before > 0 ? (turns.parts_before + static_cast<int>(serial % 2)) / 2 : (turns.parts + 1) / 2;
    if (turns.recorded >= half || !axis_aligned() || cam_a <= 0.0f || cam_d <= 0.0f || cur_recolour != nullptr ||
        cur_tint_scale != 1.0f) {
        return true;
    }
    turns.recorded++;
    part->pictures.clear();
    part->x = x;
    part->y = y;
    part->fade = fade;
    part->opacity = opacity;
    part->one_fade = opacity > 0 && opacity < 255;
    std::ranges::copy(camera_now(), part->camera);
    part->blend = cur_blend;
    part->scissor = cur_scissor;
    part->shown_pictures = 0;
    moving = part;
    label_place.reset();
    recording_start = vertex_count;
    recording_whole = true;
    return true;
}

void gfx_citro3d::label_rounded(float x, float y) {
    if (moving != nullptr) {
        label_place = {x, y};
    }
}

void gfx_citro3d::label_unfinished() {
    not_movable();
}

void gfx_citro3d::end_part() {
    if (moving != nullptr) {
        if (recording_whole && vertex_count - recording_start == 6 * moving->shown_pictures) {
            moving->drawn_serial = serial;
        }
        moving = nullptr;
        return;
    }
    if (recording == nullptr) {
        return;
    }
    flush();
    if (recording_whole) {
        recording->vertices.assign(vertices + recording_start, vertices + vertex_count);
        recording->drawn_serial = serial;
    }
    recording = nullptr;
}

void gfx_citro3d::request_bottom_drum(bool drum) {
    bottom_drum_wanted = drum && bottom_target != nullptr;
}

bool gfx_citro3d::bottom_drum_requested() {
    return bottom_drum_wanted;
}

bool gfx_citro3d::bottom_is_drum() {
    return bottom_drum;
}

void gfx_citro3d::bottom_to_log_now() {
    bottom_drum_wanted = false;
    if (bottom_drum) {
        switch_bottom(false);
    } else {
        overlay::bottom_changed(false); // before the first frame it is black
    }
}

void clear_background(Color colour) {
    if (on_texture != nullptr || discard > 0) {
        return;
    }
    clear_colour =
        static_cast<u32>(colour.r) << 24 | static_cast<u32>(colour.g) << 16 | static_cast<u32>(colour.b) << 8 | 0xFF;
    // The fill runs before this frame's drawing, wherever in the frame it is asked for; the game clears first.
    if (in_frame) {
        C3D_RenderTargetClear(top_target, C3D_CLEAR_COLOR, clear_colour, 0);
    }
}

void draw_rectangle(int x, int y, int w, int h, Color colour) {
    fill_rect({static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h)}, colour);
}

void draw_rectangle(Rect rec, Color colour) {
    fill_rect(rec, colour);
}

void draw_rectangle_rounded(Rect rec, float roundness, int segments, Color colour) {
    if (roundness <= 0.0f) {
        fill_rect(rec, colour);
        return;
    }
    if (!drawing() || invisible(colour)) {
        return;
    }
    roundness = std::min(roundness, 1.0f);
    const float radius = (rec.width > rec.height ? rec.height : rec.width) * roundness / 2;
    if (radius <= 0.0f) {
        return;
    }
    segments = corner_segments(segments, radius);
    const float x0 = rec.x + radius, x1 = rec.x + rec.width - radius;
    const float y0 = rec.y + radius, y1 = rec.y + rec.height - radius;
    use(white);
    const Rgba c = pack(colour);
    corner({x0, y0}, 0, radius, 180, segments, c);
    corner({x1, y0}, 0, radius, 270, segments, c);
    corner({x1, y1}, 0, radius, 0, segments, c);
    corner({x0, y1}, 0, radius, 90, segments, c);
    fill_rect({x0, rec.y, x1 - x0, rec.height}, colour);
    fill_rect({rec.x, y0, radius, y1 - y0}, colour);
    fill_rect({x1, y0, radius, y1 - y0}, colour);
}

void draw_rectangle_lines_ex(Rect rec, float thick, Color colour) {
    if (thick > rec.width || thick > rec.height) {
        thick = rec.width >= rec.height ? rec.height / 2 : rec.width / 2;
    }
    fill_rect({rec.x, rec.y, rec.width, thick}, colour);
    fill_rect({rec.x, rec.y - thick + rec.height, rec.width, thick}, colour);
    fill_rect({rec.x, rec.y + thick, thick, rec.height - thick * 2.0f}, colour);
    fill_rect({rec.x - thick + rec.width, rec.y + thick, thick, rec.height - thick * 2.0f}, colour);
}

void draw_rectangle_rounded_lines_ex(Rect rec, float roundness, int segments, float thick, Color colour) {
    if (roundness <= 0.0f) {
        draw_rectangle_lines_ex(rec, thick, colour);
        return;
    }
    if (!drawing() || invisible(colour)) {
        return;
    }
    roundness = std::min(roundness, 1.0f);
    const float radius = (rec.width > rec.height ? rec.height : rec.width) * roundness / 2;
    if (radius <= 0.0f) {
        return;
    }
    const float outer = radius;
    float inner = outer - thick, band = thick;
    if (inner <= 0.0f) {
        inner = 0.0f;
        band = outer;
        draw_rectangle_lines_ex({rec.x + outer, rec.y + outer, rec.width - outer * 2, rec.height - outer * 2},
                                thick - outer, colour);
    }
    segments = corner_segments(segments, outer);
    const float x0 = rec.x + outer, x1 = rec.x + rec.width - outer;
    const float y0 = rec.y + outer, y1 = rec.y + rec.height - outer;
    use(white);
    const Rgba c = pack(colour);
    corner({x0, y0}, inner, outer, 180, segments, c);
    corner({x1, y0}, inner, outer, 270, segments, c);
    corner({x1, y1}, inner, outer, 0, segments, c);
    corner({x0, y1}, inner, outer, 90, segments, c);
    fill_rect({x0, rec.y, x1 - x0, band}, colour);
    fill_rect({x0, rec.y + rec.height - band, x1 - x0, band}, colour);
    fill_rect({rec.x, y0, band, y1 - y0}, colour);
    fill_rect({rec.x + rec.width - band, y0, band, y1 - y0}, colour);
}

void draw_rectangle_lines(int x, int y, int w, int h, Color colour) {
    const float scale_x = std::hypot(cam_a, cam_b), scale_y = std::hypot(cam_c, cam_d);
    const float ox = scale_x > 0.0f ? 0.5f / scale_x : 0.0f, oy = scale_y > 0.0f ? 0.5f / scale_y : 0.0f;
    const float l = static_cast<float>(x) + ox, t = static_cast<float>(y) + oy;
    const float r = static_cast<float>(x + w) - ox, b = static_cast<float>(y + h) - oy;
    push_line({l, t}, {r, t}, colour);
    push_line({r, t}, {r, b}, colour);
    push_line({r, b}, {l, b}, colour);
    push_line({l, b}, {l, t}, colour);
}

void draw_line(int x0, int y0, int x1, int y1, Color colour) {
    push_line({static_cast<float>(x0), static_cast<float>(y0)}, {static_cast<float>(x1), static_cast<float>(y1)},
              colour);
}

void draw_texture_pro(Texture tex, Rect src, Rect dst, Vec2 origin, float rotation, Color tint) {
    const std::optional<Vec2> label = moving != nullptr ? std::exchange(label_place, std::nullopt) : std::nullopt;
    if (in_frame && discard > 0) {
        return;
    }
    const Slot* slot = slot_of(tex.id);
    if (!drawing() || slot == nullptr || slot->gpu == nullptr || invisible(tint)) {
        return;
    }
    // Negative source sizes mirror, as in the other renderers.
    const bool flip_x = src.width < 0, flip_y = (src.height < 0) != slot->bottom_up;
    src.width = std::abs(src.width);
    src.height = std::abs(src.height);
    dst.width = std::abs(dst.width);
    dst.height = std::abs(dst.height);
    if (src.width == 0.0f || src.height == 0.0f) {
        return;
    }
    const float u0 = src.x * slot->scale_x, u1 = (src.x + src.width) * slot->scale_x;
    const float v0 = src.y * slot->scale_y, v1 = (src.y + src.height) * slot->scale_y;
    const float cu0 = std::max(u0, slot->trim_x0), cu1 = std::min(u1, slot->trim_x1);
    const float cv0 = std::max(v0, slot->trim_y0), cv1 = std::min(v1, slot->trim_y1);
    if (cu0 >= cu1 || cv0 >= cv1) {
        return;
    }
    float fx0 = (cu0 - u0) / (u1 - u0), fx1 = (cu1 - u0) / (u1 - u0);
    float fy0 = (cv0 - v0) / (v1 - v0), fy1 = (cv1 - v0) / (v1 - v0);
    float left_u = cu0, right_u = cu1, top_v = cv0, bottom_v = cv1;
    if (flip_x) {
        std::swap(left_u, right_u);
        const float low = 1.0f - fx1;
        fx1 = 1.0f - fx0;
        fx0 = low;
    }
    if (flip_y) {
        std::swap(top_v, bottom_v);
        const float low = 1.0f - fy1;
        fy1 = 1.0f - fy0;
        fy0 = low;
    }
    const float lx0 = dst.width * fx0 - origin.x, lx1 = dst.width * fx1 - origin.x;
    const float ly0 = dst.height * fy0 - origin.y, ly1 = dst.height * fy1 - origin.y;
    Vec2 tl, tr, bl, br;
    MovingPart::Picture* kept = nullptr;
    if (rotation == 0.0f) {
        tl = to_screen({dst.x + lx0, dst.y + ly0});
        tr = to_screen({dst.x + lx1, dst.y + ly0});
        bl = to_screen({dst.x + lx0, dst.y + ly1});
        br = to_screen({dst.x + lx1, dst.y + ly1});
        if (axis_aligned() && cam_a > 0.0f && cam_d > 0.0f) {
            Spots& seen = spots_of(tex.id - 1);
            const Moved moved = moved_since_last_frame(seen, tl, tr.x - tl.x, bl.y - tl.y);
            note_place(seen, tl, tr.x - tl.x, bl.y - tl.y);
            if (moving != nullptr && recording_whole) {
                kept = &moving->pictures.emplace_back();
                kept->slot = tex.id - 1;
                kept->x0 = tl.x, kept->x1 = tr.x, kept->y0 = tl.y, kept->y1 = bl.y;
                kept->stored_w = cu1 - cu0, kept->stored_h = cv1 - cv0;
                kept->pixel_exact = slot->pixel_exact;
                kept->label = label.has_value();
                kept->label_x = label ? label->x : 0.0f, kept->label_y = label ? label->y : 0.0f;
            }
            // Each direction by itself: a drumroll's body is stretched sideways and keeps its height, and has to
            // sit on the same rows as its head and tail, which are not stretched.
            to_pixels(tl.x, tr.x, moved.x, cu1 - cu0, slot->pixel_exact);
            to_pixels(tl.y, bl.y, moved.y, cv1 - cv0, slot->pixel_exact);
            bl.x = tl.x;
            br.x = tr.x;
            tr.y = tl.y;
            br.y = bl.y;
        }
    } else {
        const float s = std::sin(rotation * DEG2RAD), c = std::cos(rotation * DEG2RAD);
        tl = to_screen({dst.x + lx0 * c - ly0 * s, dst.y + lx0 * s + ly0 * c});
        tr = to_screen({dst.x + lx1 * c - ly0 * s, dst.y + lx1 * s + ly0 * c});
        bl = to_screen({dst.x + lx0 * c - ly1 * s, dst.y + lx0 * s + ly1 * c});
        br = to_screen({dst.x + lx1 * c - ly1 * s, dst.y + lx1 * s + ly1 * c});
    }
    if (kept == nullptr) {
        not_movable();
    }
    const bool beside = off_screen(tl, bl, br, tr);
    if (beside) {
        if (kept == nullptr || cur_recolour != nullptr || !slot->gpu->resident) {
            return;
        }
    }
    const auto source_on = [&](const Slot& page) {
        return MovingPart::Source{left_u,       right_u,    top_v,      bottom_v,       page.page_dx,
                                  page.page_dy, page.inv_w, page.inv_h, slot->bottom_up};
    };
    const auto length = [](float x, float y) {
        return y == 0.0f ? std::abs(x) : x == 0.0f ? std::abs(y) : std::hypot(x, y);
    };
    const float drawn_w = length(tr.x - tl.x, tr.y - tl.y), drawn_h = length(bl.x - tl.x, bl.y - tl.y);
    const auto keep = [&](Gpu* gpu, const MovingPart::Source& source, Rgba colour) {
        if (kept == nullptr) {
            return;
        }
        kept->gpu = gpu;
        kept->blend = cur_blend;
        kept->source = source;
        kept->colour = colour;
        const uint8_t a = moving->opacity;
        moving->one_fade = moving->one_fade && colour == Rgba{a, a, a, a};
        moving->shown_pictures += beside ? 0 : 1;
        if (!(cur_scissor == moving->scissor) || cur_tint_added.r != 0 || cur_tint_added.g != 0 ||
            cur_tint_added.b != 0) {
            recording_whole = false;
        }
    };
    if (cur_recolour != nullptr) {
        const Slot* copy = recoloured_slot(tex.id - 1, *slot, *cur_recolour);
        if (copy == nullptr || !use(copy->gpu)) {
            return;
        }
        const MovingPart::Source source = source_on(*copy);
        const auto [uv_tl, uv_br] = texture_place(source, drawn_w, drawn_h);
        push_quad(tl, bl, br, tr, uv_tl, {uv_tl.x, uv_br.y}, uv_br, {uv_br.x, uv_tl.y}, pack(tint));
        keep(copy->gpu, source, pack(tint));
        return;
    }
    if (beside) {
        slot->gpu->used_serial = serial;
    } else if (!use(slot->gpu)) {
        return;
    }
    if (cur_tint_scale != 1.0f) {
        const auto darker = [](unsigned char c) { return static_cast<unsigned char>(c * cur_tint_scale); };
        tint = {darker(tint.r), darker(tint.g), darker(tint.b), tint.a};
    }
    const MovingPart::Source source = source_on(*slot);
    keep(slot->gpu, source, pack(tint));
    if (beside) {
        return;
    }
    const auto [uv_tl, uv_br] = texture_place(source, drawn_w, drawn_h);
    const Vec2 uv_bl{uv_tl.x, uv_br.y}, uv_tr{uv_br.x, uv_tl.y};
    // One that is kept is a single quad, by which end_part tells whether everything was kept.
    Pieces pieces = kept != nullptr ? Pieces{} : pieces_of(*slot, src, {cu0, cv0}, {cu1, cv1}, tl, bl, tr);
    pieces.mirror(flip_x, flip_y);
    if (pieces.count > 0 && slot->bottom_up) {
        recording_whole = false; // the next drawing into the texture may reach further than this one
    }
    const auto push = [&](Rgba c) {
        for (int i = 0; i < pieces.count; i++) {
            if (!push_part_of_quad(tl, bl, tr, uv_tl, uv_br, pieces.at[i], pieces.corners[i], c)) {
                pieces.count = 0; // the same for every piece
            }
        }
        if (pieces.count == 0) {
            push_quad(tl, bl, br, tr, uv_tl, uv_bl, uv_br, uv_tr, c);
        }
    };
    push(pack(tint));
    if (cur_tint_added.r != 0 || cur_tint_added.g != 0 || cur_tint_added.b != 0) {
        // The same quad once more: a flat colour added on top, as strong as the picture is opaque.
        recording_whole = false;
        flush();
        C3D_TexEnv* first = C3D_GetTexEnv(0);
        C3D_TexEnvInit(first);
        C3D_TexEnvSrc(first, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
        C3D_TexEnvOpRgb(first, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR);
        C3D_TexEnvFunc(first, C3D_Both, GPU_MODULATE);
        C3D_TexEnvSrc(first, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
        C3D_TexEnvInit(C3D_GetTexEnv(1));
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ZERO, GPU_ONE);
        push({cur_tint_added.r, cur_tint_added.g, cur_tint_added.b, 255});
        flush();
        set_colour_mode(cur_straight);
        apply_blend(cur_blend);
    }
}

void draw_text_ex(Font font, const char* text, Vec2 pos, float font_size, float spacing, Color tint) {
    if (font.texture.id == 0) {
        font = get_font_default();
    }
    if (!text || !font.glyphs || !font.recs) {
        return;
    }
    const float scale = font_size / static_cast<float>(font.baseSize);
    const float pad = static_cast<float>(font.glyphPadding);
    float ox = 0.0f, oy = 0.0f;
    GlyphLookup glyph_lookup(font, text);
    for (const char* p = text; *p;) {
        int n = 0;
        const int cp = get_codepoint_next(p, &n);
        p += n;
        if (cp == '\n') {
            oy += font_size + TEXT_LINE_SPACING;
            ox = 0.0f;
            continue;
        }
        const int gi = glyph_lookup.index(cp);
        const GlyphInfo& g = font.glyphs[gi];
        const Rect& r = font.recs[gi];
        if (cp != ' ' && cp != '\t') {
            draw_texture_pro(font.texture, {r.x - pad, r.y - pad, r.width + 2 * pad, r.height + 2 * pad},
                             {pos.x + ox + g.offsetX * scale - pad * scale,
                              pos.y + oy + g.offsetY * scale - pad * scale, (r.width + 2 * pad) * scale,
                              (r.height + 2 * pad) * scale},
                             {0, 0}, 0.0f, tint);
        }
        ox += g.advanceX == 0 ? r.width * scale + spacing : static_cast<float>(g.advanceX) * scale + spacing;
    }
}

void draw_text(const char* text, int x, int y, int font_size, Color colour) {
    font_size = std::max(font_size, 10); // raylib's default-font minimum
    draw_text_ex(get_font_default(), text, {static_cast<float>(x), static_cast<float>(y)},
                 static_cast<float>(font_size), static_cast<float>(font_size / 10), colour);
}

int measure_text(const char* text, int font_size) {
    font_size = std::max(font_size, 10);
    return static_cast<int>(
        measure_text_ex(get_font_default(), text, static_cast<float>(font_size), static_cast<float>(font_size / 10)).x);
}

Font get_font_default() {
    if (default_font.glyphCount == 0) {
        default_font = load_font_from_memory(default_font_ttf(), 32);
    }
    return default_font;
}

void begin_scissor_mode(int x, int y, int width, int height) {
    const int x0 = std::clamp(x, 0, target_w), x1 = std::clamp(x + width, 0, target_w);
    const int y0 = std::clamp(y, 0, target_h), y1 = std::clamp(y + height, 0, target_h);
    const Scissor scissor{true, x0, y0, std::max(x1 - x0, 0), std::max(y1 - y0, 0)};
    if (scissor == cur_scissor || !in_frame) {
        return;
    }
    flush();
    cur_scissor = scissor;
    apply_scissor();
}

void end_scissor_mode() {
    if (cur_scissor.on && in_frame) {
        flush();
        cur_scissor.on = false;
        apply_scissor();
    }
}

void begin_blend_mode(int mode) {
    if (ready) {
        // One number for the two that are the same here (apply_blend). A frame begins with the one, and a script's
        // additive drawing leaves the other: where only every second frame draws it (begin_part), what was kept
        // under the one mode never fitted the other, and vs. AI's song list drew every box afresh.
        set_blend(mode == blend_mode::CUSTOM_SEPARATE ? BLEND_ALPHA : mode);
    }
}

void end_blend_mode() {
    if (ready) {
        set_blend(BLEND_ALPHA);
    }
}

void set_separate_alpha_blend() {}

void begin_mode_2d(Camera2D camera) {
    const float s = std::sin(camera.rotation * DEG2RAD) * camera.zoom;
    const float c = std::cos(camera.rotation * DEG2RAD) * camera.zoom;
    cam_a = c;
    cam_b = s;
    cam_c = -s;
    cam_d = c;
    cam_tx = camera.offset.x - (c * camera.target.x - s * camera.target.y);
    cam_ty = camera.offset.y - (s * camera.target.x + c * camera.target.y);
}

void end_mode_2d() {
    cam_a = cam_d = 1.0f;
    cam_b = cam_c = cam_tx = cam_ty = 0.0f;
}

namespace {
    std::mutex mesh_mutex;

    C3D_Mtx to_c3d(const Mat4& m) { // the engine's matrices are column-major (raymath)
        const float f[16] = {m.m0, m.m1, m.m2,  m.m3,  m.m4,  m.m5,  m.m6,  m.m7,
                             m.m8, m.m9, m.m10, m.m11, m.m12, m.m13, m.m14, m.m15};
        C3D_Mtx out;
        for (int row = 0; row < 4; row++) {
            out.r[row].x = f[row];
            out.r[row].y = f[row + 4];
            out.r[row].z = f[row + 8];
            out.r[row].w = f[row + 12];
        }
        return out;
    }

    void use_2d_pipeline() {
        C3D_BindProgram(&shader_program);
        C3D_AttrInfo* attributes = C3D_GetAttrInfo();
        AttrInfo_Init(attributes);
        AttrInfo_AddLoader(attributes, 0, GPU_FLOAT, 2);         // position
        AttrInfo_AddLoader(attributes, 1, GPU_FLOAT, 2);         // texture coordinate
        AttrInfo_AddLoader(attributes, 2, GPU_UNSIGNED_BYTE, 4); // colour
        C3D_BufInfo* buffers = C3D_GetBufInfo();
        BufInfo_Init(buffers);
        BufInfo_Add(buffers, vertices, sizeof(Vertex), 3, 0x210);
        C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, projection_location,
                         on_texture != nullptr ? &on_texture->projection
                         : on_bottom           ? &bottom_projection
                                               : &projection);
        set_colour_mode(cur_straight);
        cur_gpu = nullptr;
    }
} // namespace

namespace {
    int culled_face = cull_face::BACK;
    constexpr float OUTLINE_BEHIND = -0.002f; // of the camera's depth, 1000 units; negative: nearer
    bool culling = true;

    void apply_culling() {
        if (in_3d) {
            C3D_CullFace(!culling                          ? GPU_CULL_NONE
                         : culled_face == cull_face::FRONT ? GPU_CULL_FRONT_CCW
                                                           : GPU_CULL_BACK_CCW);
        }
    }

    void use_3d_program(const Program3D& wanted) {
        if (cur_3d == &wanted) {
            return;
        }
        cur_3d = &wanted;
        C3D_BindProgram(wanted.program);
        // The outline a little nearer, or the thin line between a drum's rim and its skin breaks into dashes.
        C3D_DepthMap(true, -1.0f, &wanted == &outline_3d ? -OUTLINE_BEHIND : 0.0f);
        C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, wanted.projection, &projection_3d);
    }

    void set_3d_colours(bool outline, bool straight, Color colour) {
        C3D_TexEnv* first = C3D_GetTexEnv(0);
        C3D_TexEnvInit(first);
        C3D_TexEnvSrc(first, C3D_Alpha, GPU_TEXTURE0, GPU_CONSTANT, GPU_CONSTANT);
        C3D_TexEnvFunc(first, C3D_Alpha, GPU_MODULATE);
        if (outline || straight) {
            C3D_TexEnvSrc(first, C3D_RGB, outline ? GPU_CONSTANT : GPU_TEXTURE0, GPU_TEXTURE0, GPU_CONSTANT);
            C3D_TexEnvOpRgb(first, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR);
        } else {
            C3D_TexEnvSrc(first, C3D_RGB, GPU_TEXTURE0, GPU_CONSTANT, GPU_CONSTANT);
        }
        C3D_TexEnvFunc(first, C3D_RGB, GPU_MODULATE);
        const u32 constant = static_cast<u32>(colour.a) << 24 | static_cast<u32>(colour.b) << 16 |
                             static_cast<u32>(colour.g) << 8 | colour.r;
        C3D_TexEnvColor(first, constant);
        C3D_TexEnv* second = C3D_GetTexEnv(1);
        C3D_TexEnvInit(second);
        if (straight && !outline && (colour.r & colour.g & colour.b) != 255) {
            C3D_TexEnvSrc(second, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, GPU_CONSTANT);
            C3D_TexEnvFunc(second, C3D_RGB, GPU_MODULATE);
            C3D_TexEnvColor(second, constant);
        }
    }

    // False without VRAM for it.
    bool attach_depth(RenderTex& into) {
        const u32 needed = static_cast<u32>(into.gpu->width) * into.gpu->height * 2;
        if (needed > texture_depth_size) {
            void* memory = vramAlloc(needed);
            if (memory == nullptr) {
                return false;
            }
            if (texture_depth != nullptr) {
                vram_to_free.push_back(texture_depth);
            }
            texture_depth = memory;
            texture_depth_size = needed;
        }
        C3D_FrameBufDepth(&into.target->frameBuf, texture_depth, GPU_RB_DEPTH16);
        return true;
    }
} // namespace

void set_backface_culling(bool on) {
    culling = on;
    apply_culling();
}

void set_cull_face(int face) {
    culled_face = face;
    apply_culling();
}

// Only meshes are drawn in between (draw_mesh).
void begin_mode_3d(Camera3D camera) {
    if (!ready || !in_frame || !chara_ready || discard > 0 || in_3d) {
        discard++;
        return;
    }
    bottom_at_once();
    flush();
    recording_whole = false;
    in_3d = true;
    depth_ok = on_texture != nullptr ? attach_depth(*on_texture) : !on_bottom;
    if (on_texture != nullptr) {
        // The clear is a command of its own in the queue: what was asked for before it has to be in the queue already,
        // or it would run after it (another character's drawing, which used this depth buffer).
        hand_over_now();
        if (depth_ok) {
            C3D_RenderTargetClear(on_texture->target, C3D_CLEAR_DEPTH, 0, 0);
        }
        C3D_FrameDrawOn(on_texture->target);
        // The texture is a power of two high and wide; the picture is its top left.
        C3D_SetViewport(0, static_cast<u32>(on_texture->gpu->height - on_texture->height),
                        static_cast<u32>(on_texture->width), static_cast<u32>(on_texture->height));
    } else if (depth_ok) {
        hand_over_now();
        C3D_RenderTargetClear(top_target, C3D_CLEAR_DEPTH, 0, 0);
    }
    if (depth_ok) {
        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
    }
    C3D_AlphaTest(true, GPU_GREATER, 0); // cutout.fs: holes in a texture leave no mark in the depth buffer
    C3D_AttrInfo* attributes = C3D_GetAttrInfo();
    AttrInfo_Init(attributes);
    AttrInfo_AddLoader(attributes, 0, GPU_FLOAT, 3); // position
    AttrInfo_AddLoader(attributes, 1, GPU_FLOAT, 2); // texture coordinate
    AttrInfo_AddLoader(attributes, 2, GPU_BYTE, 4);  // normal and outline thickness
    const float aspect = static_cast<float>(target_w) / static_cast<float>(std::max(target_h, 1));
    const bool tilt = on_texture == nullptr; // the screens are mounted sideways; render textures are not
    units_per_pixel_3d = camera.fovy / static_cast<float>(std::max(target_h, 1));
    if (camera.projection == camera_projection::ORTHOGRAPHIC) {
        const float top = camera.fovy * 0.5f, right = top * aspect;
        if (tilt) {
            Mtx_OrthoTilt(&projection_3d, -right, right, -top, top, 0.01f, 1000.0f, false);
        } else {
            Mtx_Ortho(&projection_3d, -right, right, -top, top, 0.01f, 1000.0f, false);
        }
    } else if (tilt) {
        Mtx_PerspTilt(&projection_3d, camera.fovy * DEG2RAD, aspect, 0.01f, 1000.0f, false);
    } else {
        Mtx_Persp(&projection_3d, camera.fovy * DEG2RAD, aspect, 0.01f, 1000.0f, false);
    }
    Mtx_LookAt(&view_3d, FVec3_New(camera.position.x, camera.position.y, camera.position.z),
               FVec3_New(camera.target.x, camera.target.y, camera.target.z),
               FVec3_New(camera.up.x, camera.up.y, camera.up.z), false);
    cur_3d = nullptr;
    use_3d_program(chara_3d);
    apply_culling();
    cur_gpu = nullptr;
}

void end_mode_3d() {
    if (!in_3d) {
        discard = std::max(discard - 1, 0);
        return;
    }
    in_3d = false;
    C3D_CullFace(GPU_CULL_NONE);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_DepthMap(true, -1.0f, 0.0f);
    if (depth_ok) {
        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    }
    if (on_texture != nullptr) {
        C3D_SetViewport(0, 0, on_texture->gpu->width, on_texture->gpu->height);
    }
    use_2d_pipeline();
    // Thousands of triangles, drawn twice: worth starting on at once.
    if (queue_has_room()) {
        hand_over_now();
    }
}

void gfx_citro3d::upload_mesh(Mesh& mesh) {
    if (!mesh.vertices || mesh.vertexCount <= 0 || mesh.vertexCount > 65535) {
        return;
    }
    MeshGpu made;
    made.vertex_count = mesh.vertexCount;
    made.index_count = mesh.indices ? mesh.triangleCount * 3 : mesh.vertexCount;
    made.vertices = static_cast<Vertex3D*>(linearAlloc(sizeof(Vertex3D) * made.vertex_count));
    made.indices = static_cast<uint16_t*>(linearAlloc(sizeof(uint16_t) * std::max(made.index_count, 1)));
    if (made.vertices == nullptr || made.indices == nullptr) {
        linearFree(made.vertices);
        linearFree(made.indices);
        std::printf("gfx: no linear memory for a mesh of %d vertices\n", mesh.vertexCount);
        return;
    }
    for (int i = 0; i < made.vertex_count; i++) {
        Vertex3D& v = made.vertices[i];
        v.x = mesh.vertices[i * 3];
        v.y = mesh.vertices[i * 3 + 1];
        v.z = mesh.vertices[i * 3 + 2];
        v.u = mesh.texcoords ? mesh.texcoords[i * 2] : 0.0f;
        v.v = mesh.texcoords ? mesh.texcoords[i * 2 + 1] : 0.0f;
        v.nx = mesh.normals ? to_byte(mesh.normals[i * 3]) : 0;
        v.ny = mesh.normals ? to_byte(mesh.normals[i * 3 + 1]) : 0;
        v.nz = mesh.normals ? to_byte(mesh.normals[i * 3 + 2]) : 0;
        v.thickness = static_cast<int8_t>(mesh.colors ? mesh.colors[i * 4 + 1] / 2 : 127);
    }
    for (int i = 0; i < made.index_count; i++) {
        made.indices[i] = mesh.indices ? mesh.indices[i] : static_cast<uint16_t>(i);
    }
    GSPGPU_FlushDataCache(made.vertices, sizeof(Vertex3D) * made.vertex_count);
    GSPGPU_FlushDataCache(made.indices, sizeof(uint16_t) * made.index_count);
    std::scoped_lock lock(mesh_mutex);
    mesh.vaoId = next_mesh_id++;
    meshes_3d[mesh.vaoId] = made;
}

Vertex3D* gfx_citro3d::begin_mesh_pose(unsigned id) {
    std::scoped_lock lock(mesh_mutex);
    const auto found = meshes_3d.find(id);
    if (found == meshes_3d.end()) {
        return nullptr;
    }
    MeshGpu& gpu_mesh = found->second;
    if (gpu_mesh.spare == nullptr) {
        gpu_mesh.spare = static_cast<Vertex3D*>(linearAlloc(sizeof(Vertex3D) * gpu_mesh.vertex_count));
        if (gpu_mesh.spare == nullptr) {
            return nullptr;
        }
        std::memcpy(gpu_mesh.spare, gpu_mesh.vertices, sizeof(Vertex3D) * gpu_mesh.vertex_count);
    }
    return gpu_mesh.spare_is_front ? gpu_mesh.vertices : gpu_mesh.spare;
}

void gfx_citro3d::written_mesh_pose(unsigned id) {
    const Vertex3D* written = nullptr;
    size_t bytes = 0;
    {
        std::scoped_lock lock(mesh_mutex);
        const auto found = meshes_3d.find(id);
        if (found == meshes_3d.end() || found->second.spare == nullptr) {
            return;
        }
        written = found->second.spare_is_front ? found->second.vertices : found->second.spare;
        bytes = sizeof(Vertex3D) * found->second.vertex_count;
    }
    GSPGPU_FlushDataCache(written, bytes);
}

void gfx_citro3d::show_mesh_pose(const PosedMesh& mesh) {
    std::scoped_lock lock(mesh_mutex);
    const auto found = meshes_3d.find(mesh.id);
    if (found == meshes_3d.end() || found->second.spare == nullptr) {
        return;
    }
    MeshGpu& gpu_mesh = found->second;
    gpu_mesh.spare_is_front = !gpu_mesh.spare_is_front;
    gpu_mesh.lower = {mesh.lower[0], mesh.lower[1], mesh.lower[2]};
    gpu_mesh.upper = {mesh.upper[0], mesh.upper[1], mesh.upper[2]};
    gpu_mesh.posed = gpu_mesh.bounded = true;
}

void gfx_citro3d::unload_mesh(Mesh& mesh) {
    std::scoped_lock lock(mesh_mutex);
    const auto found = meshes_3d.find(mesh.vaoId);
    if (found == meshes_3d.end()) {
        return;
    }
    meshes_to_free.push_back(found->second); // freed once the GPU has finished the frame that may draw it
    meshes_3d.erase(found);
    mesh.vaoId = 0;
}

Vec2 get_screen_to_world_2d(Vec2 position, Camera2D camera) {
    const float zoom = camera.zoom != 0.0f ? camera.zoom : 1.0f;
    return {(position.x - camera.offset.x) / zoom + camera.target.x,
            (position.y - camera.offset.y) / zoom + camera.target.y};
}
Vec2 get_world_to_screen_2d(Vec2 position, Camera2D camera) {
    return {(position.x - camera.target.x) * camera.zoom + camera.offset.x,
            (position.y - camera.target.y) * camera.zoom + camera.offset.y};
}

namespace gfx_citro3d {
    Texture load_prescaled(const Image& image, float scale) {
        if (image.data == nullptr || image.width <= 0 || image.height <= 0 || scale <= 0.0f) {
            return {};
        }
        return make_runtime(image, scale);
    }

    Texture load_within(const Image& image, int longest) {
        if (image.data == nullptr || image.width <= 0 || image.height <= 0) {
            return {};
        }
        return make_runtime(image, 1.0f, longest);
    }

    Texture make_live_picture(int width, int height, uint16_t*& texels) {
        std::scoped_lock lock(texture_mutex);
        Slot slot;
        slot.gpu = make_gpu(power_of_two(width), power_of_two(height), GPU_RGB565);
        if (slot.gpu == nullptr) {
            return {};
        }
        texels = static_cast<uint16_t*>(slot.gpu->tex.data);
        slot.stored_w = width;
        slot.stored_h = height;
        slot.scale_x = slot.scale_y = 1.0f;
        slot.trim_x1 = static_cast<float>(width);
        slot.trim_y1 = static_cast<float>(height);
        slot.inv_w = 1.0f / slot.gpu->tex.width;
        slot.inv_h = 1.0f / slot.gpu->tex.height;
        return register_slot(slot, width, height);
    }

    bool may_be_drawing(const Texture& texture) {
        std::scoped_lock lock(texture_mutex);
        const Slot* slot = slot_of(texture.id);
        return slot != nullptr && slot->gpu != nullptr && slot->gpu->used_serial == serial;
    }
} // namespace gfx_citro3d

Texture load_texture_from_image(Image image, bool) {
    if (image.data == nullptr || image.width <= 0 || image.height <= 0) {
        return {};
    }
    if (const baked::Found found = baked::of_image(image)) {
        return make_baked(found);
    }
    return image.mipmaps == gfx_citro3d::MODEL_PICTURE ? make_model_picture(image) : make_runtime(image);
}

void unload_texture(Texture texture) {
    std::scoped_lock lock(texture_mutex);
    if (texture.id == 0 || texture.id > slots.size() || !slots[texture.id - 1].live) {
        return;
    }
    Slot& slot = slots[texture.id - 1];
    forget_recoloured(texture.id - 1);
    release_gpu(slot.gpu);
    slot = {};
    free_slots.push_back(texture.id - 1);
    texture_live--;
}

void gfx_citro3d::read_page_now(const Texture& texture) {
    std::scoped_lock lock(texture_mutex);
    if (texture.id == 0 || texture.id > slots.size()) {
        return;
    }
    Gpu* gpu = slots[texture.id - 1].gpu;
    if (gpu != nullptr && gpu->page_key != 0 && !gpu->resident && page_bytes + gpu->bytes <= PAGE_BUDGET) {
        page_in(gpu);
    }
}

int live_texture_count() {
    return texture_live.load(std::memory_order_relaxed);
}

// Everything is stored at the screen's scale and filtered; only render textures take a choice.
void set_texture_filter(Texture texture, int filter) {
    for (auto& [id, into] : render_textures) {
        if (into.gpu != nullptr && into.texture_id == texture.id) {
            const GPU_TEXTURE_FILTER_PARAM param =
                filter == texture_filter::BILINEAR || filter == texture_filter::TRILINEAR ? GPU_LINEAR : GPU_NEAREST;
            C3D_TexSetFilter(&into.gpu->tex, param, param);
        }
    }
}
void set_texture_wrap(Texture, int) {}

void update_texture(Texture texture, const void* pixels) {
    std::scoped_lock lock(texture_mutex);
    const Slot* slot = slot_of(texture.id);
    if (slot == nullptr || slot->gpu == nullptr || slot->gpu->page_key != 0 || slot->gpu->format != GPU_RGBA8 ||
        pixels == nullptr) {
        return;
    }
    store_scaled(slot->gpu->tex, static_cast<const uint8_t*>(pixels), texture.width, texture.height, texture.format,
                 slot->stored_w, slot->stored_h);
    slot->gpu->pixels_id = Gpu::next_pixels_id++;
    forget_recoloured(texture.id - 1);
}

bool is_texture_valid(Texture texture) {
    return texture.id != 0 && texture.width > 0 && texture.height > 0;
}

// Read back from the GPU's memory: stored at screen scale, so it comes out enlarged.
Image load_image_from_texture(Texture texture) {
    if (!is_texture_valid(texture)) {
        return {};
    }
    Image image = gen_image_color(texture.width, texture.height, Color(0, 0, 0, 0));
    std::scoped_lock lock(texture_mutex);
    const Slot* slot = slot_of(texture.id);
    if (image.data == nullptr || slot == nullptr || slot->gpu == nullptr) {
        return image;
    }
    if (!slot->gpu->resident && (slot->gpu->page_key == 0 || page_in(slot->gpu) != PageIn::DONE)) {
        return image;
    }
    if (slot->model_picture) {
        image.mipmaps = gfx_citro3d::MODEL_PICTURE; // recoloured, it becomes one again
    }
    const size_t row_bytes = static_cast<size_t>(image.width) * 4;
    uint8_t* out = static_cast<uint8_t*>(image.data);
    int row_before = -1;
    for (int y = 0; y < image.height; y++) {
        const int sy = std::min(static_cast<int>(static_cast<float>(y) * slot->scale_y), slot->stored_h - 1);
        if (sy == row_before) {
            std::memcpy(out, out - row_bytes, row_bytes);
            out += row_bytes;
            continue;
        }
        row_before = sy;
        int pixel_before = -1;
        for (int x = 0; x < image.width; x++, out += 4) {
            const int sx = std::min(static_cast<int>(static_cast<float>(x) * slot->scale_x), slot->stored_w - 1);
            if (sx == pixel_before) {
                std::memcpy(out, out - 4, 4);
                continue;
            }
            pixel_before = sx;
            if (sx < slot->trim_x0 || sx >= slot->trim_x1 || sy < slot->trim_y0 || sy >= slot->trim_y1) {
                continue;
            }
            const u32 in =
                read_pixel(*slot->gpu, sx + static_cast<int>(slot->page_dx), sy + static_cast<int>(slot->page_dy));
            const u32 a = in & 0xFF;
            if (a == 0) {
                continue;
            }
            out[0] = static_cast<uint8_t>(std::min<u32>(255, (in >> 24) * 255 / a));
            out[1] = static_cast<uint8_t>(std::min<u32>(255, (in >> 16 & 0xFF) * 255 / a));
            out[2] = static_cast<uint8_t>(std::min<u32>(255, (in >> 8 & 0xFF) * 255 / a));
            out[3] = static_cast<uint8_t>(a);
        }
    }
    return image;
}

void retain_texture_pixels(Texture, Image) {}

Image load_image_from_screen() {
    Image image = gen_image_color(SCREEN_WIDTH, SCREEN_HEIGHT, Color(0, 0, 0, 255));
    u16 width = 0, height = 0;
    gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &width, &height); // for its size
    const auto* pixels = static_cast<const u8*>(gfx_citro3d::top_picture());
    if (image.data == nullptr || pixels == nullptr || gfxGetScreenFormat(GFX_TOP) != GSP_BGR8_OES ||
        width != SCREEN_HEIGHT || height != SCREEN_WIDTH) {
        return image;
    }
    // The frame buffer holds the screen's columns, each from the bottom up, as B G R.
    auto* out = static_cast<uint8_t*>(image.data);
    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        for (int x = 0; x < SCREEN_WIDTH; x++) {
            const u8* p = pixels + (static_cast<size_t>(x) * SCREEN_HEIGHT + (SCREEN_HEIGHT - 1 - y)) * 3;
            uint8_t* q = out + (static_cast<size_t>(y) * SCREEN_WIDTH + x) * 4;
            q[0] = p[2];
            q[1] = p[1];
            q[2] = p[0];
        }
    }
    return image;
}

// Each file the game loads has a stand-in (ShaderKind); any other gets id 0, so code with a fallback takes it.
Shader load_shader(const char*, const char* fragment) {
    const std::string_view file = fragment != nullptr ? fragment : "";
    ShaderInfo info;
    if (file.ends_with("colortransform.fs")) {
        info.kind = ShaderKind::RECOLOUR;
    } else if (file.ends_with("outline_fxaa.fs")) {
        info.kind = ShaderKind::TINT;
    } else if (file.ends_with("outline.fs")) {
        info.kind = ShaderKind::OUTLINE;
    } else if (file.ends_with("cutout.fs") || file.ends_with("face.fs")) {
        info.kind = ShaderKind::PLAIN;
    } else {
        return {};
    }
    size_t id = 1;
    while (id < shaders.size() && shaders[id].kind != ShaderKind::FREE) {
        id++;
    }
    if (id >= shaders.size()) {
        shaders.resize(id + 1);
    }
    shaders[id] = info;
    Shader shader;
    shader.id = static_cast<unsigned>(id);
    return shader;
}
void unload_shader(Shader shader) {
    if (shader.id < shaders.size() && cur_recolour == &shaders[shader.id]) {
        cur_recolour = nullptr;
    }
    if (shader.id != 0 && shader.id < shaders.size()) {
        shaders[shader.id].kind = ShaderKind::FREE;
    }
}
bool is_shader_valid(Shader shader) {
    return shader.id != 0;
}
constexpr int SOURCE_COLOUR = 0, TARGET_COLOUR = 1, OTHER_UNIFORM = 2, TINT_AMOUNT = 3, OUTLINE_PARAM = 4;
int get_shader_location(Shader, const char* name) {
    const std::string_view wanted = name != nullptr ? name : "";
    return wanted == "sourceColor"                            ? SOURCE_COLOUR
           : wanted == "targetColor" || wanted == "tintColor" ? TARGET_COLOUR
           : wanted == "tintAmount"                           ? TINT_AMOUNT
           : wanted == "outlineParam"                         ? OUTLINE_PARAM
                                                              : OTHER_UNIFORM;
}
void set_shader_value(Shader shader, int location, const void* value, int type) {
    if (shader.id == 0 || shader.id >= shaders.size() || value == nullptr) {
        return;
    }
    ShaderInfo& info = shaders[shader.id];
    if (type == shader_uniform::VEC3 && (location == SOURCE_COLOUR || location == TARGET_COLOUR)) {
        std::memcpy(location == SOURCE_COLOUR ? info.source : info.target, value, 3 * sizeof(float));
    } else if (type == shader_uniform::FLOAT && location == TINT_AMOUNT) {
        std::memcpy(&info.amount, value, sizeof(float));
    } else if (type == shader_uniform::VEC2 && location == OUTLINE_PARAM) {
        std::memcpy(&info.outline_px, value, sizeof(float));
    }
}
void begin_shader_mode(Shader shader) {
    // `shaders` may grow while a screen loads, so the pointer is taken afresh at every begin.
    const ShaderInfo* info = shader.id != 0 && shader.id < shaders.size() ? &shaders[shader.id] : nullptr;
    cur_recolour = info != nullptr && info->kind == ShaderKind::RECOLOUR ? info : nullptr;
    if (info != nullptr && info->kind == ShaderKind::TINT) {
        const auto byte = [](float unit) {
            return static_cast<unsigned char>(std::clamp(unit, 0.0f, 1.0f) * 255.0f + 0.5f);
        };
        cur_tint_scale = 1.0f - std::clamp(info->amount, 0.0f, 1.0f);
        cur_tint_added = {byte(info->target[0]), byte(info->target[1]), byte(info->target[2]), 255};
    }
}
void end_shader_mode() {
    cur_recolour = nullptr;
    cur_tint_scale = 1.0f;
    cur_tint_added = {0, 0, 0, 0};
}

// Without VRAM, drawing into it is thrown away.
RenderTarget load_render_texture(int width, int height) {
    RenderTarget target;
    target.id = next_render_texture_id++;
    width = std::clamp(width, 1, MAX_TEXTURE);
    height = std::clamp(height, 1, MAX_TEXTURE);
    RenderTex made;
    made.width = width;
    made.height = height;
    std::scoped_lock lock(texture_mutex);
    if (ready) {
        Gpu* gpu = new Gpu;
        const int tex_w = power_of_two(width), tex_h = power_of_two(height);
        if (C3D_TexInitVRAM(&gpu->tex, static_cast<u16>(tex_w), static_cast<u16>(tex_h), GPU_RGBA8)) {
            // Shown pixel for pixel: filtering could only blend neighbouring rows (a seam under the background's
            // walking characters).
            C3D_TexSetFilter(&gpu->tex, GPU_NEAREST, GPU_NEAREST);
            C3D_TexSetWrap(&gpu->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            gpu->refs = 1;
            gpu->width = static_cast<uint16_t>(tex_w);
            gpu->height = static_cast<uint16_t>(tex_h);
            gpu->resident = true;
            made.target = C3D_RenderTargetCreateFromTex(&gpu->tex, GPU_TEXFACE_2D, 0, -1);
            if (made.target == nullptr) {
                C3D_TexDelete(&gpu->tex);
                delete gpu;
            } else {
                made.gpu = gpu;
                // Not turned like the screens: x to the right, y down, the top row at the texture's top (v = 1),
                // as the pictures are stored.
                Mtx_Ortho(&made.projection, 0.0f, static_cast<float>(tex_w), static_cast<float>(tex_h), 0.0f, 1.0f,
                          -1.0f, true);
            }
        } else {
            delete gpu;
        }
    }
    if (made.gpu == nullptr) {
        if (failed.fetch_add(1) < 5) {
            std::printf("gfx: no VRAM for a %dx%d render texture\n", width, height);
        }
        return {}; // id 0: the caller draws without one
    }
    Slot slot;
    made.gpu->refs++;
    slot.gpu = made.gpu;
    slot.stored_w = width;
    slot.stored_h = height;
    slot.scale_x = slot.scale_y = 1.0f;
    slot.trim_x1 = static_cast<float>(width);
    slot.trim_y1 = static_cast<float>(height);
    slot.inv_w = 1.0f / made.gpu->width;
    slot.inv_h = 1.0f / made.gpu->height;
    slot.pixel_exact = true;
    slot.bottom_up = true;
    target.texture = register_slot(slot, width, height);
    made.texture_id = target.texture.id;
    render_textures[target.id] = made;
    std::printf("gfx: render texture %dx%d made (%zu now)\n", width, height, render_textures.size());
    return target;
}

void unload_render_texture(RenderTarget target) {
    if (const auto found = render_textures.find(target.id); found != render_textures.end()) {
        if (on_texture == &found->second) {
            end_texture_mode();
        }
        if (found->second.target != nullptr && ready) { // after the GPU is shut down there is nothing to delete
            if (in_frame) {
                targets_to_delete.push_back(found->second.target);
            } else {
                C3D_RenderTargetDelete(found->second.target);
            }
        }
        {
            std::scoped_lock lock(texture_mutex);
            release_gpu(found->second.gpu); // the render texture's reference; the slot's goes with the texture
        }
        render_textures.erase(found);
    }
    unload_texture(target.texture);
}

namespace {
    Scissor texture_saved_scissor;
    int texture_saved_w = SCREEN_WIDTH, texture_saved_h = SCREEN_HEIGHT;
} // namespace

void begin_texture_mode(RenderTarget target) {
    const auto found = render_textures.find(target.id);
    if (!ready || !in_frame || on_texture != nullptr || discard > 0 || found == render_textures.end() ||
        found->second.target == nullptr) {
        discard++;
        return;
    }
    bottom_at_once();
    flush();
    recording_whole = false;
    RenderTex& into = found->second;
    if (into.gpu->used_serial == serial) {
        hand_over_now(); // used in this frame already: the clear below must not run ahead of that
    }
    on_texture = &into;
    into.gpu->used_serial = serial;
    C3D_RenderTargetClear(into.target, C3D_CLEAR_COLOR, 0, 0);
    into.gpu->drawn.clear();
    C3D_FrameDrawOn(into.target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, projection_location, &into.projection);
    texture_saved_w = target_w;
    texture_saved_h = target_h;
    target_w = into.width;
    target_h = into.height;
    texture_saved_scissor = cur_scissor;
    apply_scissor();
}

void end_texture_mode() {
    if (on_texture == nullptr) {
        discard = std::max(discard - 1, 0);
        return;
    }
    flush();
    on_texture = nullptr;
    C3D_FrameDrawOn(on_bottom ? bottom_target : top_target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, projection_location, on_bottom ? &bottom_projection : &projection);
    target_w = texture_saved_w;
    target_h = texture_saved_h;
    cur_scissor = texture_saved_scissor;
    apply_scissor();
}

bool get_mesh_bounds(const Mesh& mesh, Vec3& lower, Vec3& upper) {
    const auto posed = [&] {
        std::scoped_lock lock(mesh_mutex);
        const auto found = meshes_3d.find(mesh.vaoId);
        if (found == meshes_3d.end() || !found->second.posed) {
            return false;
        }
        lower = found->second.lower;
        upper = found->second.upper;
        return true;
    };
    if (posed()) {
        return true;
    }
    gfx_citro3d::finish_poses();
    if (posed()) {
        return true;
    }
    return cpu_mesh_bounds(mesh, lower, upper);
}
void draw_model(Model, Vec3, float, Color) {}

namespace {
    // Upstream's outline is this line plus three texels from its last pass; here the line does both. A thinner one
    // breaks up at 240 lines.
    constexpr float OUTLINE_WIDER = 1.8f;

    void note_mesh_in_texture(const MeshGpu& mesh, const C3D_Mtx& modelview, float wider) {
        auto& drawn = on_texture->gpu->drawn;
        C3D_Mtx to_clip;
        Mtx_Multiply(&to_clip, &projection_3d, &modelview);
        const C3D_FVec& w = to_clip.r[3];
        if (!mesh.bounded || w.x != 0.0f || w.y != 0.0f || w.z != 0.0f || w.w != 1.0f) {
            drawn.add(0.0f, 0.0f, 1e6f, 1e6f);
            return;
        }
        const auto reach = [&](const C3D_FVec& row, float push, float pixels, float& middle, float& half) {
            middle = row.x * (mesh.lower.x + mesh.upper.x) * 0.5f + row.y * (mesh.lower.y + mesh.upper.y) * 0.5f +
                     row.z * (mesh.lower.z + mesh.upper.z) * 0.5f + row.w;
            half = std::abs(row.x) * (mesh.upper.x - mesh.lower.x) * 0.5f +
                   std::abs(row.y) * (mesh.upper.y - mesh.lower.y) * 0.5f +
                   std::abs(row.z) * (mesh.upper.z - mesh.lower.z) * 0.5f + std::abs(push) * wider;
            half = half * 0.5f * pixels + 2.0f;
        };
        const auto width = static_cast<float>(on_texture->width), height = static_cast<float>(on_texture->height);
        float x, y, half_x, half_y;
        reach(to_clip.r[0], projection_3d.r[0].x, width, x, half_x);
        reach(to_clip.r[1], projection_3d.r[1].y, height, y, half_y);
        x = (1.0f + x) * 0.5f * width;
        y = (1.0f - y) * 0.5f * height;
        drawn.add(x - half_x, y - half_y, x + half_x, y + half_y);
    }
} // namespace

void draw_mesh(Mesh mesh, Material material, Mat4 transform) {
    if (!in_3d) {
        return;
    }
    const ShaderInfo* shader =
        material.shader.id != 0 && material.shader.id < shaders.size() ? &shaders[material.shader.id] : nullptr;
    const bool outline = shader != nullptr && shader->kind == ShaderKind::OUTLINE;
    MeshGpu gpu_mesh;
    {
        std::scoped_lock lock(mesh_mutex);
        const auto found = meshes_3d.find(mesh.vaoId);
        if (found == meshes_3d.end()) {
            return;
        }
        if (on_texture != nullptr && !found->second.bounded && found->second.vertex_count > 0) {
            MeshBounds bounds;
            const Vertex3D* const all = found->second.front();
            for (int i = 0; i < found->second.vertex_count; i++) {
                bounds.include({all[i].x, all[i].y, all[i].z});
            }
            found->second.lower = bounds.lower;
            found->second.upper = bounds.upper;
            found->second.bounded = true;
        }
        gpu_mesh = found->second;
    }
    Gpu* gpu = white;
    float uv[4] = {1.0f, -1.0f, 0.0f, 1.0f}; // a 0..1 picture filling its texture, top row at v = 1
    Color tint = Color::WHITE;
    if (material.maps != nullptr) {
        tint = material.maps[material_map::DIFFUSE].color;
        if (const Slot* slot = slot_of(material.maps[material_map::DIFFUSE].texture.id);
            slot != nullptr && slot->gpu != nullptr &&
            (slot->gpu->resident.load(std::memory_order_acquire) || page_in_for_draw(slot->gpu))) {
            gpu = slot->gpu;
            uv[0] = (slot->trim_x1 - slot->trim_x0) * slot->inv_w;
            uv[1] = -(slot->trim_y1 - slot->trim_y0) * slot->inv_h;
            uv[2] = (slot->trim_x0 + slot->page_dx) * slot->inv_w;
            uv[3] = 1.0f - (slot->trim_y0 + slot->page_dy) * slot->inv_h;
        }
    }
    gpu->used_serial = serial;
    C3D_TexBind(0, &gpu->tex);
    use_3d_program(outline ? outline_3d : chara_3d);
    set_3d_colours(outline, gpu->straight, outline ? Color{13, 13, 13, 255} : tint);
    C3D_Mtx model = to_c3d(transform), modelview;
    Mtx_Multiply(&modelview, &view_3d, &model);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, cur_3d->modelview, &modelview);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, cur_3d->uvmap, uv[0], uv[1], uv[2], uv[3]);
    const float wider = outline ? shader->outline_px * OUTLINE_WIDER * units_per_pixel_3d : 0.0f;
    if (outline) {
        // The models' thickness is a byte: 127 stands for all of it.
        C3D_FVUnifSet(GPU_VERTEX_SHADER, cur_3d->outline, wider / 127.0f, 0.0f, 0.0f, 0.0f);
    }
    if (on_texture != nullptr) {
        note_mesh_in_texture(gpu_mesh, modelview, wider);
    }
    C3D_BufInfo* buffers = C3D_GetBufInfo();
    BufInfo_Init(buffers);
    BufInfo_Add(buffers, gpu_mesh.front(), sizeof(Vertex3D), 3, 0x210);
    C3D_DrawElements(GPU_TRIANGLES, gpu_mesh.index_count, C3D_UNSIGNED_SHORT, gpu_mesh.indices);
    frame.batches++;
}

void update_mesh_buffer(Mesh mesh, int index, const void* data, int data_size, int offset) {
    gfx_citro3d::finish_poses();
    std::scoped_lock lock(mesh_mutex);
    const auto found = meshes_3d.find(mesh.vaoId);
    if (found == meshes_3d.end() || data == nullptr) {
        return;
    }
    MeshGpu& gpu_mesh = found->second;
    if (index == 3) {
        const auto* colours = static_cast<const unsigned char*>(data);
        for (Vertex3D* copy : {gpu_mesh.vertices, gpu_mesh.spare}) {
            for (int i = 0; copy != nullptr && offset == 0 && i < data_size / 4 && i < gpu_mesh.vertex_count; i++) {
                copy[i].thickness = static_cast<int8_t>(colours[i * 4 + 1] / 2);
            }
            if (copy != nullptr) {
                GSPGPU_FlushDataCache(copy, sizeof(Vertex3D) * gpu_mesh.vertex_count);
            }
        }
        return;
    }
    if (gpu_mesh.posed && index != 1) {
        return; // places and normals reach the GPU with the next pose, made from the arrays the caller has changed
    }
    const int floats = index == 1 ? 2 : 3;
    const float* values = static_cast<const float*>(data);
    const int first = offset / static_cast<int>(sizeof(float) * floats);
    const int count = data_size / static_cast<int>(sizeof(float) * floats);
    for (Vertex3D* copy : {gpu_mesh.vertices, gpu_mesh.spare}) {
        if (copy == nullptr) {
            continue;
        }
        for (int i = 0; i < count && first + i < gpu_mesh.vertex_count; i++) {
            Vertex3D& v = copy[first + i];
            if (index == 0) {
                gpu_mesh.bounded = false;
                v.x = values[i * 3], v.y = values[i * 3 + 1], v.z = values[i * 3 + 2];
            } else if (index == 2) {
                v.nx = to_byte(values[i * 3]), v.ny = to_byte(values[i * 3 + 1]), v.nz = to_byte(values[i * 3 + 2]);
            } else {
                v.u = values[i * 2], v.v = values[i * 2 + 1];
            }
        }
        GSPGPU_FlushDataCache(copy, sizeof(Vertex3D) * gpu_mesh.vertex_count);
    }
}

void set_material_texture(Material* material, int map_type, Texture texture) {
    if (material != nullptr && material->maps != nullptr && map_type >= 0 && map_type < 12) {
        material->maps[map_type].texture = texture;
    }
}
