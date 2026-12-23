#pragma once

// Shared between the files of the bgfx backend only; the game sees gfx.h.

#include <array>
#include <bgfx/bgfx.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "../gfx.h"

namespace gfx_bgfx {

    // raylib enum values the game passes through gfx.h
    constexpr int FILTER_POINT = 0, FILTER_BILINEAR = 1;
    constexpr int WRAP_REPEAT = 0, WRAP_CLAMP = 1, WRAP_MIRROR = 2;
    constexpr int BLEND_ALPHA = 0, BLEND_MULTIPLIED = 2, BLEND_ADD_COLORS = 3, BLEND_SUBTRACT_COLORS = 4,
                  BLEND_ALPHA_PREMULTIPLY = 5;

    struct TextureSlot {
        bgfx::TextureHandle handle = BGFX_INVALID_HANDLE;
        int filter = FILTER_POINT; // raylib's defaults
        int wrap = WRAP_REPEAT;
        std::vector<uint8_t> cpu_rgba;
    };

    struct ProgramSlot {
        bgfx::ProgramHandle program = BGFX_INVALID_HANDLE;
        bgfx::ProgramHandle skinned = BGFX_INVALID_HANDLE;
        std::vector<std::string> names; // index = shader "location"
        std::vector<bgfx::UniformHandle> uniforms;
        std::vector<std::array<float, 4>> values;
        bool skin_normals = false; // the skinned variant reads u_skinNormal
        bool sprite_color = false;
        int source_color = -1, target_color = -1; // locations, when sprite_color
        bool color_dirty = true;
        std::array<float, 4> color_transform{0, 1, 1, 0};
    };

    struct TargetSlot {
        bgfx::FrameBufferHandle fb = BGFX_INVALID_HANDLE;
        unsigned color = 0; // texture id
        int width = 0, height = 0;
        bool window = false; // swap chain of another native window, presented by bgfx::frame()
    };

    struct Pass {
        bgfx::ViewId view = 0;
        unsigned target = 0; // render target id, 0 = screen
        int width = 0, height = 0;
        bool flip = false; // RT stored bottom-up like GL so the game's negative-height sampling holds
        bool clear = false;
        unsigned submits = 0;
    };

    struct Scissor {
        bool on = false;
        uint16_t x = 0, y = 0, w = 0, h = 0;
        bool operator==(const Scissor&) const = default;
    };

    template<class Handle>
    void destroy_handle(Handle& handle) {
        if (bgfx::isValid(handle)) {
            bgfx::destroy(handle);
            handle = BGFX_INVALID_HANDLE;
        }
    }

    // Reuses the first dead slot (per `alive`) or appends; returns index + 1.
    template<class T, class Alive>
    unsigned add_slot(std::vector<T>& slots, const T& slot, Alive alive) {
        for (size_t i = 0; i < slots.size(); i++) {
            if (!alive(slots[i])) {
                slots[i] = slot;
                return static_cast<unsigned>(i) + 1;
            }
        }
        slots.push_back(slot);
        return static_cast<unsigned>(slots.size());
    }

    // gfx_bgfx.cpp: frame, pass and draw state
    extern const bgfx::Caps* caps;
    extern Pass pass;
    extern unsigned submits_this_frame;
    extern bool screen_drawn; // a screen view this frame has a clear or a draw
    extern uint64_t cur_blend;
    extern uint64_t custom_separate_blend;
    extern Scissor cur_scissor;
    extern std::array<float, 16> cur_model;
    extern bool in_3d;

    constexpr std::array<float, 16> identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    uint32_t advance_frame(uint8_t flags = BGFX_FRAME_NONE);
    uint64_t blend_state(int mode);
    // Starts a new view on `target` (0 = screen). Draws before it stay in earlier views.
    void open_pass(unsigned target, bool clear = false, Color clear_color = {});

    // draw_2d.cpp: the sprite and vertex batches
    extern bgfx::UniformHandle s_tex_color;
    void init_2d();
    void shutdown_2d();
    void flush();
    // Submits the bound buffers and textures with the current scissor and the program's uniforms.
    void submit_draw(const ProgramSlot& slot, bgfx::ProgramHandle program, uint64_t state);
    void reset_batch_buffers();
    bool batch_uses_texture(unsigned texture);
    void flush_program(unsigned program);
    void release_program(unsigned program);

    // textures.cpp
    extern std::vector<TargetSlot> targets; // id = index + 1, so id 0 stays "none"
    extern unsigned white_texture;
    unsigned add_slot(const TargetSlot& t);
    TextureSlot* texture_slot(unsigned id);
    uint32_t sampler_flags(const TextureSlot& t);
    void clear_pending_uploads();
    void shutdown_textures();

    // shaders.cpp
    extern std::vector<ProgramSlot> programs; // [0] = default 2D program
    ProgramSlot make_sprite_program();
    ProgramSlot make_default_mesh_program();
    void destroy_program(ProgramSlot& slot);
    void init_shaders();
    void shutdown_shaders();

    // mesh.cpp
    void init_3d();
    void shutdown_3d();
    void advance_skin_frames();
    void clear_skin_frames();
    void upload_mesh(Mesh& mesh);

} // namespace gfx_bgfx
