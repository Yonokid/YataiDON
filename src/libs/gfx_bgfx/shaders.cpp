#include <iterator>
#include <spdlog/spdlog.h>
#include <string>
#include <utility>

#include "internal.h"

#ifdef _WIN32
#include "shaders/dxbc/fs_2d.sc.bin.h"
#include "shaders/dxbc/fs_colortransform.sc.bin.h"
#include "shaders/dxbc/fs_cutout.sc.bin.h"
#include "shaders/dxbc/fs_face.sc.bin.h"
#include "shaders/dxbc/fs_mesh.sc.bin.h"
#include "shaders/dxbc/fs_outline.sc.bin.h"
#include "shaders/dxbc/fs_outline_fxaa.sc.bin.h"
#include "shaders/dxbc/fs_sprite.sc.bin.h"
#include "shaders/dxbc/vs_2d.sc.bin.h"
#include "shaders/dxbc/vs_mesh.sc.bin.h"
#include "shaders/dxbc/vs_mesh_skin.sc.bin.h"
#include "shaders/dxbc/vs_outline.sc.bin.h"
#include "shaders/dxbc/vs_outline_skin.sc.bin.h"
#include "shaders/dxbc/vs_sprite.sc.bin.h"
#endif
#ifdef __APPLE__
#include "shaders/metal/fs_2d.sc.bin.h"
#include "shaders/metal/fs_colortransform.sc.bin.h"
#include "shaders/metal/fs_cutout.sc.bin.h"
#include "shaders/metal/fs_face.sc.bin.h"
#include "shaders/metal/fs_mesh.sc.bin.h"
#include "shaders/metal/fs_outline.sc.bin.h"
#include "shaders/metal/fs_outline_fxaa.sc.bin.h"
#include "shaders/metal/fs_sprite.sc.bin.h"
#include "shaders/metal/vs_2d.sc.bin.h"
#include "shaders/metal/vs_mesh.sc.bin.h"
#include "shaders/metal/vs_mesh_skin.sc.bin.h"
#include "shaders/metal/vs_outline.sc.bin.h"
#include "shaders/metal/vs_outline_skin.sc.bin.h"
#include "shaders/metal/vs_sprite.sc.bin.h"
#endif
#include "shaders/essl/fs_2d.sc.bin.h"
#include "shaders/essl/fs_colortransform.sc.bin.h"
#include "shaders/essl/fs_cutout.sc.bin.h"
#include "shaders/essl/fs_face.sc.bin.h"
#include "shaders/essl/fs_mesh.sc.bin.h"
#include "shaders/essl/fs_outline.sc.bin.h"
#include "shaders/essl/fs_outline_fxaa.sc.bin.h"
#include "shaders/essl/fs_sprite.sc.bin.h"
#include "shaders/essl/vs_2d.sc.bin.h"
#include "shaders/essl/vs_mesh.sc.bin.h"
#include "shaders/essl/vs_mesh_skin.sc.bin.h"
#include "shaders/essl/vs_outline.sc.bin.h"
#include "shaders/essl/vs_outline_skin.sc.bin.h"
#include "shaders/essl/vs_sprite.sc.bin.h"
#include "shaders/glsl/fs_2d.sc.bin.h"
#include "shaders/glsl/fs_colortransform.sc.bin.h"
#include "shaders/glsl/fs_cutout.sc.bin.h"
#include "shaders/glsl/fs_face.sc.bin.h"
#include "shaders/glsl/fs_mesh.sc.bin.h"
#include "shaders/glsl/fs_outline.sc.bin.h"
#include "shaders/glsl/fs_outline_fxaa.sc.bin.h"
#include "shaders/glsl/fs_sprite.sc.bin.h"
#include "shaders/glsl/vs_2d.sc.bin.h"
#include "shaders/glsl/vs_mesh.sc.bin.h"
#include "shaders/glsl/vs_mesh_skin.sc.bin.h"
#include "shaders/glsl/vs_outline.sc.bin.h"
#include "shaders/glsl/vs_outline_skin.sc.bin.h"
#include "shaders/glsl/vs_sprite.sc.bin.h"
#include "shaders/spirv/fs_2d.sc.bin.h"
#include "shaders/spirv/fs_colortransform.sc.bin.h"
#include "shaders/spirv/fs_cutout.sc.bin.h"
#include "shaders/spirv/fs_face.sc.bin.h"
#include "shaders/spirv/fs_mesh.sc.bin.h"
#include "shaders/spirv/fs_outline.sc.bin.h"
#include "shaders/spirv/fs_outline_fxaa.sc.bin.h"
#include "shaders/spirv/fs_sprite.sc.bin.h"
#include "shaders/spirv/vs_2d.sc.bin.h"
#include "shaders/spirv/vs_mesh.sc.bin.h"
#include "shaders/spirv/vs_mesh_skin.sc.bin.h"
#include "shaders/spirv/vs_outline.sc.bin.h"
#include "shaders/spirv/vs_outline_skin.sc.bin.h"
#include "shaders/spirv/vs_sprite.sc.bin.h"

using namespace gfx_bgfx;

namespace gfx_bgfx {

    std::vector<ProgramSlot> programs;

} // namespace gfx_bgfx

namespace {

    unsigned add_program(const ProgramSlot& p) { // index; [0] is the default program
        return add_slot(programs, p, [](const ProgramSlot& s) { return bgfx::isValid(s.program); }) - 1;
    }

    // Shader binaries per backend family; the active renderer picks one at program creation.
    struct Bin {
        const uint8_t *spv, *glsl, *essl, *dxbc, *mtl;
        uint32_t spv_size, glsl_size, essl_size, dxbc_size, mtl_size;

        std::pair<const uint8_t*, uint32_t> pick() const {
            switch (bgfx::getRendererType()) {
            case bgfx::RendererType::OpenGL:
                return {glsl, glsl_size};
            case bgfx::RendererType::OpenGLES:
                return {essl, essl_size};
            case bgfx::RendererType::Direct3D11:
            case bgfx::RendererType::Direct3D12:
                return {dxbc, dxbc_size};
            case bgfx::RendererType::Metal:
                return {mtl, mtl_size};
            default:
                return {spv, spv_size};
            }
        }
    };
#ifdef _WIN32
#define BIN_DXBC(name) name##_dxbc
#define BIN_DXBC_SIZE(name) sizeof(name##_dxbc)
#else
#define BIN_DXBC(name) nullptr
#define BIN_DXBC_SIZE(name) 0u
#endif
#ifdef __APPLE__
#define BIN_MTL(name) name##_mtl
#define BIN_MTL_SIZE(name) sizeof(name##_mtl)
#else
#define BIN_MTL(name) nullptr
#define BIN_MTL_SIZE(name) 0u
#endif
#define BIN(name)                                                                                                      \
    Bin {                                                                                                              \
        name##_spv, name##_glsl, name##_essl, BIN_DXBC(name), BIN_MTL(name), sizeof(name##_spv), sizeof(name##_glsl),  \
            sizeof(name##_essl), BIN_DXBC_SIZE(name), BIN_MTL_SIZE(name)                                               \
    }

    bgfx::ShaderHandle make_shader(const Bin& bin) {
        const auto [data, size] = bin.pick();
        return bgfx::createShader(bgfx::makeRef(data, size));
    }

    ProgramSlot make_program(const Bin& vs, const Bin& fs) {
        ProgramSlot p;
        p.program = bgfx::createProgram(make_shader(vs), make_shader(fs), true);
        return p;
    }

    ProgramSlot make_mesh_program(const Bin& vs, const Bin& skin_vs, const Bin& fs) {
        auto program = make_program(vs, fs);
        program.skinned = make_program(skin_vs, fs).program;
        return program;
    }

} // namespace

namespace gfx_bgfx {

    ProgramSlot make_sprite_program() {
        return make_program(BIN(vs_sprite), BIN(fs_sprite));
    }

    ProgramSlot make_default_mesh_program() {
        return make_mesh_program(BIN(vs_mesh), BIN(vs_mesh_skin), BIN(fs_mesh));
    }

    void destroy_program(ProgramSlot& slot) {
        destroy_handle(slot.program);
        destroy_handle(slot.skinned);
        for (auto& uniform : slot.uniforms) {
            destroy_handle(uniform);
        }
        slot = {};
    }

    void init_shaders() {
        programs.push_back(make_program(BIN(vs_2d), BIN(fs_2d)));
    }

    void shutdown_shaders() {
        for (auto& program : programs) {
            destroy_program(program);
        }
        programs.clear();
    }

} // namespace gfx_bgfx

// ---- shaders --------------------------------------------------------------------------

Shader load_shader(const char* vs_path, const char* fs_path) {
    // The game's GLSL files, by fragment stage, as their shader/bgfx ports. The vertex stage
    // follows from it: 2D (dummy.vs / pass.vs), mesh (raylib's default) or the outline hull.
    struct Port {
        const char* fs;
        Bin vs_bin, fs_bin;
        const Bin* skin_vs = nullptr;
    };
    static const Bin skin_mesh = BIN(vs_mesh_skin), skin_outline = BIN(vs_outline_skin);
    static const Port ports[] = {
        {"colortransform.fs", BIN(vs_2d), BIN(fs_colortransform)},
        {"outline_fxaa.fs", BIN(vs_2d), BIN(fs_outline_fxaa)},
        {"cutout.fs", BIN(vs_mesh), BIN(fs_cutout), &skin_mesh},
        {"face.fs", BIN(vs_mesh), BIN(fs_face), &skin_mesh},
        {"outline.fs", BIN(vs_outline), BIN(fs_outline), &skin_outline},
    };
    const std::string fs = fs_path ? fs_path : "";
    Shader shader;
    for (const Port& p : ports) {
        if (fs.ends_with(std::string("/") + p.fs)) {
            shader.id = add_program(p.skin_vs ? make_mesh_program(p.vs_bin, *p.skin_vs, p.fs_bin)
                                              : make_program(p.vs_bin, p.fs_bin));
            programs[shader.id].skin_normals = p.skin_vs == &skin_outline;
            programs[shader.id].sprite_color = fs.ends_with("/colortransform.fs");
            return shader;
        }
    }
    spdlog::warn("bgfx: shader '{}' + '{}' not ported", vs_path ? vs_path : "default", fs);
    return shader;
}

void unload_shader(Shader shader) {
    if (!is_shader_valid(shader)) {
        return;
    }
    release_program(shader.id);
    destroy_program(programs[shader.id]);
}

bool is_shader_valid(Shader shader) {
    return shader.id && shader.id < programs.size() && bgfx::isValid(programs[shader.id].program);
}

int get_shader_location(Shader shader, const char* name) {
    if (!is_shader_valid(shader)) {
        return -1;
    }
    ProgramSlot& p = programs[shader.id];
    for (size_t i = 0; i < p.names.size(); i++) {
        if (p.names[i] == name) {
            return static_cast<int>(i);
        }
    }
    p.names.emplace_back(name);
    p.uniforms.push_back(bgfx::createUniform(name, bgfx::UniformType::Vec4));
    p.values.push_back({});
    const int location = static_cast<int>(p.names.size()) - 1;
    if (p.names.back() == "sourceColor") {
        p.source_color = location;
    } else if (p.names.back() == "targetColor") {
        p.target_color = location;
    }
    return location;
}

void set_shader_value(Shader shader, int loc, const void* value, int uniform_type) {
    if (!is_shader_valid(shader) || loc < 0 || static_cast<size_t>(loc) >= programs[shader.id].values.size()) {
        return;
    }
    const int n = uniform_type == shader_uniform::VEC3 ? 3 : uniform_type == shader_uniform::VEC2 ? 2 : 1;
    auto& v = programs[shader.id].values[loc];
    std::array<float, 4> updated{};
    std::memcpy(updated.data(), value, n * sizeof(float));
    if (std::memcmp(v.data(), updated.data(), sizeof(updated)) == 0) {
        return;
    }
    flush_program(shader.id); // queued vertices keep the previous uniform values
    v = updated;
    programs[shader.id].color_dirty = true;
}
