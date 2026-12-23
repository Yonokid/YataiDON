#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <optional>
#include <spdlog/spdlog.h>
#include <string>

#include "../gfx/glyph_lookup.h"
#include "internal.h"

using namespace gfx_bgfx;

namespace gfx_bgfx {

    bgfx::UniformHandle s_tex_color = BGFX_INVALID_HANDLE;

} // namespace gfx_bgfx

namespace {

    constexpr int TEXT_LINE_SPACING = 2; // raylib's default, matches measure_text_ex

    inline std::array<float, 3> sprite_rgb_to_hsv(const std::array<float, 4>& color) {
        const float r = color[0], g = color[1], b = color[2];
        const std::array<float, 4> p =
            g >= b ? std::array{g, b, 0.0f, -1.0f / 3.0f} : std::array{b, g, -1.0f, 2.0f / 3.0f};
        const std::array<float, 4> q = r >= p[0] ? std::array{r, p[1], p[2], p[0]} : std::array{p[0], p[1], p[3], r};
        const float d = q[0] - std::min(q[3], q[1]);
        constexpr float epsilon = 1.0e-10f;
        return {std::abs(q[2] + (q[3] - q[1]) / (6.0f * d + epsilon)), d / (q[0] + epsilon), q[0]};
    }

    inline std::array<float, 4> sprite_color_transform(const std::array<float, 4>& source,
                                                       const std::array<float, 4>& target) {
        const auto from = sprite_rgb_to_hsv(source), to = sprite_rgb_to_hsv(target);
        return {to[0] - from[0], from[1] > 0 ? to[1] / from[1] : 1.0f, from[2] > 0 ? to[2] / from[2] : 1.0f, 1.0f};
    }

    struct alignas(64) SpriteInstance {
        std::array<float, 4> rectangle;
        std::array<float, 4> uv;
        std::array<float, 4> origin_rotation;
        std::array<float, 4> color_transform;

        static SpriteInstance make(Rect destination, std::array<float, 4> uv, Vec2 origin, float rotation, Color tint,
                                   uint32_t texture_index, std::array<float, 4> transform) {
            // Integer-valued floats preserve every packed bit without relying on NaN payloads.
            const uint32_t rg =
                tint.r | (uint32_t{tint.g} << 8) | (texture_index << 16) | (uint32_t{transform[3] > 0.5f} << 19);
            transform[3] = static_cast<float>(tint.b | (uint32_t{tint.a} << 8));
            return {{destination.x, destination.y, destination.width, destination.height},
                    uv,
                    {origin.x, origin.y, rotation, static_cast<float>(rg)},
                    transform};
        }
    };

    static_assert(sizeof(SpriteInstance) == 64);

    class SpriteTextures {
        std::array<unsigned, 8> textures{};
        unsigned used = 0;

    public:
        static constexpr unsigned capacity = 8;
        unsigned size() const { return used; }
        unsigned operator[](unsigned index) const { return textures[index]; }
        bool contains(unsigned texture) const {
            return std::find(textures.begin(), textures.begin() + used, texture) != textures.begin() + used;
        }
        void clear() { used = 0; }

        template<class Flush>
        unsigned add(unsigned texture, Flush flush) {
            for (unsigned i = 0; i < used; ++i) {
                if (textures[i] == texture) {
                    return i;
                }
            }
            if (used == capacity) {
                flush();
                clear();
            }
            textures[used] = texture;
            return used++;
        }
    };

    // Keep adjacent submissions in one transient page; discard every range when
    // bgfx advances its frame and recycles the underlying storage.
    class TransientRanges {
        uint32_t capacity = 0;
        uint32_t used = 0;

    public:
        void reset() { capacity = used = 0; }

        template<class Reserve>
        std::optional<uint32_t> allocate(uint32_t count, Reserve reserve) {
            if (capacity - used < count) {
                const uint32_t available = reserve(std::max(count, 4096u));
                capacity = available >= count ? available : 0;
                used = 0;
            }
            if (capacity < count) {
                return std::nullopt;
            }
            const uint32_t first = used;
            used += count;
            return first;
        }
    };

    struct Vertex {
        float x, y, z, u, v;
        uint32_t rgba; // bytes r,g,b,a in memory
    };

    bgfx::VertexLayout layout;
    Font default_font;

    ProgramSlot sprite_program;
    bool gpu_sprites_enabled = false;
    SpriteTextures sprite_textures;
    std::array<bgfx::UniformHandle, SpriteTextures::capacity> sprite_samplers = [] {
        std::array<bgfx::UniformHandle, SpriteTextures::capacity> handles;
        for (auto& handle : handles) {
            handle = BGFX_INVALID_HANDLE;
        }
        return handles;
    }();
    bgfx::VertexBufferHandle sprite_quad = BGFX_INVALID_HANDLE;
    std::vector<SpriteInstance> sprite_instances;
    bgfx::InstanceDataBuffer instance_page{};
    TransientRanges instance_ranges;
    bgfx::TransientVertexBuffer vertex_page{};
    TransientRanges vertex_ranges;
    uint32_t transform_cache = UINT32_MAX;
    std::array<float, 16> transform_value{};

    // batch state
    std::vector<Vertex> verts;
    unsigned cur_texture = 0;
    unsigned cur_program = 0; // index into programs
    bool cur_lines = false;
    bool cur_sprites = false;

    void warn_dropped_draws() {
        static bool warned = false;
        if (!warned) {
            spdlog::warn("bgfx: transient buffer full, dropping draws");
            warned = true;
        }
    }

    // Whether a rectangle misses the current pass; rotated cameras are never tested.
    bool offscreen(float left, float top, float right, float bottom) {
        if (cur_model[1] != 0.0f || cur_model[4] != 0.0f) {
            return false;
        }
        const float x0 = left * cur_model[0] + cur_model[12], x1 = right * cur_model[0] + cur_model[12];
        const float y0 = top * cur_model[5] + cur_model[13], y1 = bottom * cur_model[5] + cur_model[13];
        return std::max(x0, x1) < -1.0f || std::min(x0, x1) > pass.width + 1.0f || std::max(y0, y1) < -1.0f ||
               std::min(y0, y1) > pass.height + 1.0f;
    }

    bool sprite_compatible(unsigned program) {
        return program == 0 || programs[program].sprite_color;
    }

    std::array<float, 4> current_color_transform() {
        auto& program = programs[cur_program];
        if (program.sprite_color && program.color_dirty) {
            const auto value = [&](int location) {
                return location < 0 ? std::array<float, 4>{} : program.values[location];
            };
            program.color_transform = sprite_color_transform(value(program.source_color), value(program.target_color));
            program.color_dirty = false;
        }
        return program.color_transform;
    }

} // namespace

namespace gfx_bgfx {

    void submit_draw(const ProgramSlot& slot, bgfx::ProgramHandle program, uint64_t state) {
        if (cur_scissor.on) {
            bgfx::setScissor(cur_scissor.x, cur_scissor.y, cur_scissor.w, cur_scissor.h);
        }
        for (size_t i = 0; i < slot.uniforms.size(); i++) {
            bgfx::setUniform(slot.uniforms[i], slot.values[i].data());
        }
        bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | cur_blend | state);
        bgfx::submit(pass.view, program);
        submits_this_frame++;
        pass.submits++;
        screen_drawn |= pass.target == 0;
    }

    void flush() {
        if (verts.empty() && sprite_instances.empty()) {
            return;
        }
        if (cur_sprites) {
            const auto count = static_cast<uint32_t>(sprite_instances.size());
            const auto first = instance_ranges.allocate(count, [&](uint32_t requested) {
                const uint32_t capacity = std::max(count, std::min(requested, 256u));
                const uint32_t available = bgfx::getAvailInstanceDataBuffer(capacity, sizeof(SpriteInstance));
                if (available >= count) {
                    bgfx::allocInstanceDataBuffer(&instance_page, available, sizeof(SpriteInstance));
                }
                return available;
            });
            if (!first) {
                warn_dropped_draws();
                sprite_instances.clear();
                sprite_textures.clear();
                return;
            }
            std::memcpy(instance_page.data + *first * sizeof(SpriteInstance), sprite_instances.data(),
                        count * sizeof(SpriteInstance));
            bgfx::setVertexBuffer(0, sprite_quad);
            bgfx::setInstanceDataBuffer(&instance_page, *first, count);
        } else {
            const auto n = static_cast<uint32_t>(verts.size());
            const auto first = vertex_ranges.allocate(n, [&](uint32_t requested) {
                const uint32_t capacity = bgfx::getAvailTransientVertexBuffer(requested, layout);
                if (capacity >= n) {
                    bgfx::allocTransientVertexBuffer(&vertex_page, capacity, layout);
                }
                return capacity;
            });
            if (!first) {
                warn_dropped_draws();
                verts.clear();
                return;
            }
            std::memcpy(vertex_page.data + *first * sizeof(Vertex), verts.data(), n * sizeof(Vertex));
            bgfx::setVertexBuffer(0, &vertex_page, *first, n);
        }
        if (transform_cache == UINT32_MAX || transform_value != cur_model) {
            transform_value = cur_model;
            transform_cache = bgfx::setTransform(cur_model.data());
        } else {
            bgfx::setTransform(transform_cache);
        }
        if (cur_sprites) {
            for (unsigned stage = 0; stage < SpriteTextures::capacity; ++stage) {
                const auto id = stage < sprite_textures.size() ? sprite_textures[stage] : white_texture;
                const TextureSlot* texture = texture_slot(id);
                if (!texture) {
                    texture = texture_slot(white_texture);
                }
                bgfx::setTexture(static_cast<uint8_t>(stage), sprite_samplers[stage], texture->handle,
                                 sampler_flags(*texture));
            }
        } else {
            const TextureSlot* tex = texture_slot(cur_texture);
            if (!tex) {
                tex = texture_slot(white_texture);
            }
            bgfx::setTexture(0, s_tex_color, tex->handle, sampler_flags(*tex));
        }
        const ProgramSlot& prog = cur_sprites ? sprite_program : programs[cur_program];
        submit_draw(prog, prog.program, cur_lines ? BGFX_STATE_PT_LINES : 0);
        verts.clear();
        sprite_instances.clear();
        sprite_textures.clear();
    }

    void init_2d() {
        layout.begin()
            .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
            .end();
        s_tex_color = bgfx::createUniform("s_texColor", bgfx::UniformType::Sampler);
        gpu_sprites_enabled = false;
        if (caps->limits.maxInstanceData >= 4 && caps->limits.maxVertexAttributes >= 5 &&
            caps->limits.maxTextureSamplers >= SpriteTextures::capacity) {
            sprite_instances.reserve(256);
            constexpr float corners[] = {0, 0, 0, 0, 1, 0, 1, 1, 0, 0, 0, 0, 1, 1, 0, 1, 0, 0};
            bgfx::VertexLayout quad_layout;
            quad_layout.begin().add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float).end();
            sprite_quad = bgfx::createVertexBuffer(bgfx::copy(corners, sizeof(corners)), quad_layout);
            sprite_program = make_sprite_program();
            for (unsigned stage = 0; stage < SpriteTextures::capacity; ++stage) {
                const std::string name = "s_sprite" + std::to_string(stage);
                sprite_samplers[stage] = bgfx::createUniform(name.c_str(), bgfx::UniformType::Sampler);
            }
            gpu_sprites_enabled =
                bgfx::isValid(sprite_quad) && bgfx::isValid(sprite_program.program) &&
                std::ranges::all_of(sprite_samplers, [](const auto& sampler) { return bgfx::isValid(sampler); });
        }

        Image white = gen_image_color(1, 1, Color::WHITE);
        white_texture = load_texture_from_image(white).id;
        unload_image(white);

        default_font = load_font_from_memory(default_font_ttf(), 32);
    }

    void shutdown_2d() {
        gpu_sprites_enabled = false;
        verts.clear();
        sprite_instances.clear();
        sprite_textures.clear();
        instance_ranges.reset();
        cur_sprites = false;
        destroy_handle(sprite_quad);
        destroy_program(sprite_program);
        for (auto& sampler : sprite_samplers) {
            destroy_handle(sampler);
        }
        destroy_handle(s_tex_color);
    }

    void reset_batch_buffers() {
        vertex_ranges.reset();
        instance_ranges.reset();
        transform_cache = UINT32_MAX;
    }

    bool batch_uses_texture(unsigned texture) {
        return cur_sprites ? sprite_textures.contains(texture) : cur_texture == texture;
    }

    // Submits what is queued with `program` before its uniforms change. Sprites carry their colors
    // per instance, so they can stay queued.
    void flush_program(unsigned program) {
        if (cur_program == program && !(cur_sprites && gpu_sprites_enabled && programs[program].sprite_color)) {
            flush();
        }
    }

    void release_program(unsigned program) {
        if (cur_program == program) {
            flush();
            cur_program = 0;
        }
    }

} // namespace gfx_bgfx

namespace {

    void use(unsigned texture, bool lines, bool sprites = false) {
        if ((!sprites && texture != cur_texture) || lines != cur_lines || sprites != cur_sprites) {
            flush();
            cur_texture = texture;
            cur_lines = lines;
            cur_sprites = sprites;
        }
    }

    uint32_t pack(Color c) {
        return static_cast<uint32_t>(c.r) | static_cast<uint32_t>(c.g) << 8 | static_cast<uint32_t>(c.b) << 16 |
               static_cast<uint32_t>(c.a) << 24;
    }

    void push_quad(Vec2 tl, Vec2 bl, Vec2 br, Vec2 tr, Vec2 uv_tl, Vec2 uv_bl, Vec2 uv_br, Vec2 uv_tr, Color c) {
        const uint32_t col = pack(c);
        const Vertex a{tl.x, tl.y, 0, uv_tl.x, uv_tl.y, col}, b{bl.x, bl.y, 0, uv_bl.x, uv_bl.y, col},
            d{br.x, br.y, 0, uv_br.x, uv_br.y, col}, e{tr.x, tr.y, 0, uv_tr.x, uv_tr.y, col};
        verts.insert(verts.end(), {a, b, d, a, d, e});
    }

    void push_triangle(Vec2 a, Vec2 b, Vec2 c, Color color) {
        const uint32_t col = pack(color);
        verts.insert(verts.end(),
                     {Vertex{a.x, a.y, 0, 0, 0, col}, Vertex{b.x, b.y, 0, 0, 0, col}, Vertex{c.x, c.y, 0, 0, 0, col}});
    }

    void push_line(Vec2 a, Vec2 b, Color c) {
        use(white_texture, true);
        const uint32_t col = pack(c);
        verts.insert(verts.end(), {Vertex{a.x, a.y, 0, 0, 0, col}, Vertex{b.x, b.y, 0, 0, 0, col}});
    }

    void fill_rect(Rect r, Color c) {
        if (sprite_compatible(cur_program) && !in_3d && gpu_sprites_enabled) {
            if (r.width < 0) {
                r.x += r.width;
                r.width = -r.width;
            }
            if (r.height < 0) {
                r.y += r.height;
                r.height = -r.height;
            }
            Texture white;
            white.id = white_texture;
            white.width = white.height = 1;
            draw_texture_pro(white, {0, 0, 1, 1}, r, {}, 0, c);
            return;
        }
        use(white_texture, false);
        push_quad({r.x, r.y}, {r.x, r.y + r.height}, {r.x + r.width, r.y + r.height}, {r.x + r.width, r.y}, {0, 0},
                  {0, 1}, {1, 1}, {1, 0}, c);
    }

    // raylib's automatic segment count for a quarter circle of `radius`
    int corner_segments(int segments, float radius) {
        if (segments >= 1) {
            return segments;
        }
        const float th = acosf(2 * powf(1 - 0.5f / radius, 2) - 1);
        const int s = static_cast<int>(ceilf((2 * std::numbers::pi_v<float> / th) / 4.0f));
        return s > 0 ? s : 4;
    }

    // Annulus sector (inner may be 0) around `center` from `start_deg`, 90 degrees.
    void corner(Vec2 center, float inner, float outer, float start_deg, int segments, Color c) {
        const float step = 90.0f / static_cast<float>(segments);
        for (int i = 0; i < segments; i++) {
            const float a0 = (start_deg + step * i) * deg2rad, a1 = (start_deg + step * (i + 1)) * deg2rad;
            const Vec2 o0{center.x + cosf(a0) * outer, center.y + sinf(a0) * outer};
            const Vec2 o1{center.x + cosf(a1) * outer, center.y + sinf(a1) * outer};
            const Vec2 i0{center.x + cosf(a0) * inner, center.y + sinf(a0) * inner};
            const Vec2 i1{center.x + cosf(a1) * inner, center.y + sinf(a1) * inner};
            push_triangle(i0, o1, o0, c);
            if (inner > 0.0f) {
                push_triangle(i0, i1, o1, c);
            }
        }
    }

} // namespace

void begin_shader_mode(Shader shader) {
    const unsigned prog = is_shader_valid(shader) ? shader.id : 0;
    if (prog != cur_program) {
        if (!gpu_sprites_enabled || !sprite_compatible(prog) || !sprite_compatible(cur_program) || !verts.empty()) {
            flush();
        }
        cur_program = prog;
    }
}

void end_shader_mode() {
    begin_shader_mode(Shader{});
}

// ---- drawing --------------------------------------------------------------------------

void draw_texture_pro(Texture tex, Rect src, Rect dst, Vec2 origin, float rotation, Color tint) {
    if (!texture_slot(tex.id)) {
        return;
    }
    if (sprite_compatible(cur_program) && tint.a == 0 &&
        (cur_blend == blend_state(BLEND_ALPHA) || cur_blend == custom_separate_blend)) {
        return;
    }
    const float w = static_cast<float>(tex.width), h = static_cast<float>(tex.height);
    bool flip_x = false;
    if (src.width < 0) {
        flip_x = true;
        src.width *= -1;
    }
    if (src.height < 0) {
        src.y -= src.height;
    }
    dst.width = std::abs(dst.width);
    dst.height = std::abs(dst.height);

    if (sprite_compatible(cur_program) && !in_3d && gpu_sprites_enabled) {
        const float left = dst.x - origin.x, top = dst.y - origin.y;
        if (rotation == 0.0f && offscreen(left, top, left + dst.width, top + dst.height)) {
            return;
        }
        const float u0 = src.x / w, u1 = (src.x + src.width) / w;
        use(tex.id, false, true);
        const auto texture_index = sprite_textures.add(tex.id, [] { flush(); });
        static_assert(SpriteTextures::capacity <= 8);
        sprite_instances.push_back(
            SpriteInstance::make(dst, {flip_x ? u1 : u0, src.y / h, flip_x ? u0 : u1, (src.y + src.height) / h}, origin,
                                 rotation * deg2rad, tint, texture_index, current_color_transform()));
        return;
    }

    Vec2 tl, tr, bl, br;
    if (rotation == 0.0f) {
        const float x = dst.x - origin.x, y = dst.y - origin.y;
        tl = {x, y};
        tr = {x + dst.width, y};
        bl = {x, y + dst.height};
        br = {x + dst.width, y + dst.height};
    } else {
        const float s = sinf(rotation * deg2rad), c = cosf(rotation * deg2rad);
        const float dx = -origin.x, dy = -origin.y;
        tl = {dst.x + dx * c - dy * s, dst.y + dx * s + dy * c};
        tr = {dst.x + (dx + dst.width) * c - dy * s, dst.y + (dx + dst.width) * s + dy * c};
        bl = {dst.x + dx * c - (dy + dst.height) * s, dst.y + dx * s + (dy + dst.height) * c};
        br = {dst.x + (dx + dst.width) * c - (dy + dst.height) * s,
              dst.y + (dx + dst.width) * s + (dy + dst.height) * c};
    }
    // Both supported sprite programs leave vertex positions unchanged.
    if (sprite_compatible(cur_program) && !in_3d &&
        offscreen(std::min({tl.x, tr.x, bl.x, br.x}), std::min({tl.y, tr.y, bl.y, br.y}),
                  std::max({tl.x, tr.x, bl.x, br.x}), std::max({tl.y, tr.y, bl.y, br.y}))) {
        return;
    }
    const float u0 = src.x / w, u1 = (src.x + src.width) / w;
    const float v0 = src.y / h, v1 = (src.y + src.height) / h;
    use(tex.id, false);
    if (flip_x) {
        push_quad(tl, bl, br, tr, {u1, v0}, {u1, v1}, {u0, v1}, {u0, v0}, tint);
    } else {
        push_quad(tl, bl, br, tr, {u0, v0}, {u0, v1}, {u1, v1}, {u1, v0}, tint);
    }
}

void draw_rectangle(Rect rec, Color color) {
    fill_rect(rec, color);
}

void draw_rectangle(int x, int y, int w, int h, Color color) {
    fill_rect({static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h)}, color);
}

void draw_rectangle_lines_ex(Rect rec, float thick, Color color) {
    if (thick > rec.width || thick > rec.height) {
        thick = rec.width >= rec.height ? rec.height / 2 : rec.width / 2;
    }
    fill_rect({rec.x, rec.y, rec.width, thick}, color);
    fill_rect({rec.x, rec.y - thick + rec.height, rec.width, thick}, color);
    fill_rect({rec.x, rec.y + thick, thick, rec.height - thick * 2.0f}, color);
    fill_rect({rec.x - thick + rec.width, rec.y + thick, thick, rec.height - thick * 2.0f}, color);
}

void draw_rectangle_lines(int x, int y, int w, int h, Color color) {
    const float ox = 0.5f / cur_model[0], oy = 0.5f / cur_model[5]; // pixel centers, as raylib
    const float l = static_cast<float>(x) + ox, t = static_cast<float>(y) + oy, r = static_cast<float>(x + w) - ox,
                b = static_cast<float>(y + h) - oy;
    push_line({l, t}, {r, t}, color);
    push_line({r, t}, {r, b}, color);
    push_line({r, b}, {l, b}, color);
    push_line({l, b}, {l, t}, color);
}

void draw_line(int x0, int y0, int x1, int y1, Color color) {
    push_line({static_cast<float>(x0), static_cast<float>(y0)}, {static_cast<float>(x1), static_cast<float>(y1)},
              color);
}

void draw_rectangle_rounded(Rect rec, float roundness, int segments, Color color) {
    if (roundness <= 0.0f) {
        fill_rect(rec, color);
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
    use(white_texture, false);
    corner({x0, y0}, 0, radius, 180, segments, color);
    corner({x1, y0}, 0, radius, 270, segments, color);
    corner({x1, y1}, 0, radius, 0, segments, color);
    corner({x0, y1}, 0, radius, 90, segments, color);
    fill_rect({x0, rec.y, x1 - x0, rec.height}, color);
    fill_rect({rec.x, y0, radius, y1 - y0}, color);
    fill_rect({x1, y0, radius, y1 - y0}, color);
}

void draw_rectangle_rounded_lines_ex(Rect rec, float roundness, int segments, float thick, Color color) {
    if (roundness <= 0.0f) {
        draw_rectangle_lines_ex(rec, thick, color);
        return;
    }
    roundness = std::min(roundness, 1.0f);
    const float radius = (rec.width > rec.height ? rec.height : rec.width) * roundness / 2;
    if (radius <= 0.0f) {
        return;
    }
    // ponytail: inward outlines only (thick >= 0), the only kind the game draws
    const float outer = radius;
    float inner = outer - thick, band = thick;
    if (inner <= 0.0f) {
        inner = 0.0f;
        band = outer;
        draw_rectangle_lines_ex({rec.x + outer, rec.y + outer, rec.width - outer * 2, rec.height - outer * 2},
                                thick - outer, color);
    }
    segments = corner_segments(segments, outer);
    const float x0 = rec.x + outer, x1 = rec.x + rec.width - outer;
    const float y0 = rec.y + outer, y1 = rec.y + rec.height - outer;
    use(white_texture, false);
    corner({x0, y0}, inner, outer, 180, segments, color);
    corner({x1, y0}, inner, outer, 270, segments, color);
    corner({x1, y1}, inner, outer, 0, segments, color);
    corner({x0, y1}, inner, outer, 90, segments, color);
    fill_rect({x0, rec.y, x1 - x0, band}, color);
    fill_rect({x0, rec.y + rec.height - band, x1 - x0, band}, color);
    fill_rect({rec.x, y0, band, y1 - y0}, color);
    fill_rect({rec.x + rec.width - band, y0, band, y1 - y0}, color);
}

void draw_text_ex(Font font, const char* text, Vec2 pos, float font_size, float spacing, Color tint) {
    if (font.texture.id == 0) {
        font = default_font;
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

void draw_text(const char* text, int x, int y, int font_size, Color color) {
    font_size = std::max(font_size, 10); // raylib's default-font minimum
    draw_text_ex(default_font, text, {static_cast<float>(x), static_cast<float>(y)}, static_cast<float>(font_size),
                 static_cast<float>(font_size / 10), color);
}

int measure_text(const char* text, int font_size) {
    font_size = std::max(font_size, 10);
    return static_cast<int>(
        measure_text_ex(default_font, text, static_cast<float>(font_size), static_cast<float>(font_size / 10)).x);
}

Font get_font_default() {
    return default_font;
}
