#include <algorithm>
#include <cstring>
#include <spdlog/spdlog.h>

#include "../../platform/platform.h"
#include "internal.h"

using namespace gfx_bgfx;

namespace gfx_bgfx {

    std::vector<TargetSlot> targets;
    unsigned white_texture = 0;

} // namespace gfx_bgfx

namespace {

    std::vector<TextureSlot> textures; // id = index + 1

    // Texture data queued for the next bgfx::frame(). bgfx uploads it all inside that call,
    // so a screen that loads hundreds of textures would hitch on its first frame.
    size_t pending_upload_bytes = 0;
    const TextureUploadBudget upload_budget = platform_texture_upload_budget();

    void flush_uploads_if_idle() {
        if (pending_upload_bytes >= upload_budget.flush_bytes &&
            (submits_this_frame == 0 || upload_budget.flush_after_draws)) {
            advance_frame(BGFX_FRAME_FLUSH);
            pending_upload_bytes = 0;
        }
    }

    unsigned add_slot(const TextureSlot& t) {
        return add_slot(textures, t, [](const TextureSlot& s) { return bgfx::isValid(s.handle); });
    }

    // The image as RGBA8, converted into a copy only when needed.
    class Rgba8 {
        Image image;
        bool owned;

    public:
        explicit Rgba8(Image source) : image(source), owned(source.format != pixel_format::RGBA8) {
            if (owned) {
                image = image_copy(source);
                image_format(&image, pixel_format::RGBA8);
            }
        }
        ~Rgba8() {
            if (owned) {
                unload_image(image);
            }
        }
        Rgba8(const Rgba8&) = delete;
        Rgba8& operator=(const Rgba8&) = delete;
        const Image* operator->() const { return &image; }
        size_t bytes() const { return static_cast<size_t>(image.width) * image.height * 4; }
    };

    unsigned upload_texture(Image image, bool mipmaps) {
        const Rgba8 rgba(image);
        int levels = 1;
        if (mipmaps) {
            for (int w = rgba->width, h = rgba->height; w > 1 || h > 1;
                 w = std::max(1, w / 2), h = std::max(1, h / 2)) {
                levels++;
            }
        }
        TextureSlot slot;
        slot.handle = bgfx::createTexture2D(static_cast<uint16_t>(rgba->width), static_cast<uint16_t>(rgba->height),
                                            levels > 1, 1, bgfx::TextureFormat::RGBA8);
        if (!bgfx::isValid(slot.handle)) {
            // updateTexture2D on an invalid handle dereferences a null handle block inside bgfx
            spdlog::error("bgfx: could not create {}x{} texture (max {}, {} slots in use), skipping", rgba->width,
                          rgba->height, caps->limits.maxTextureSize, textures.size());
            return 0;
        }
        // ponytail: box-filtered mips on the CPU; GPU generation if load time ever matters
        const auto* level = static_cast<const uint8_t*>(rgba->data);
        std::vector<uint8_t> next, prev;
        int w = rgba->width, h = rgba->height;
        for (int mip = 0; mip < levels; mip++) {
            const size_t row_bytes = static_cast<size_t>(w) * 4;
            const size_t rows_per_upload = std::max<size_t>(1, upload_budget.chunk_bytes / row_bytes);
            for (int y = 0; y < h;) {
                const int upload_height = static_cast<int>(std::min<size_t>(h - y, rows_per_upload));
                const uint32_t upload_bytes = static_cast<uint32_t>(row_bytes * upload_height);
                bgfx::updateTexture2D(slot.handle, 0, static_cast<uint8_t>(mip), 0, static_cast<uint16_t>(y),
                                      static_cast<uint16_t>(w), static_cast<uint16_t>(upload_height),
                                      bgfx::copy(level + static_cast<size_t>(y) * row_bytes, upload_bytes));
                pending_upload_bytes += upload_bytes;
                flush_uploads_if_idle();
                y += upload_height;
            }
            if (mip + 1 == levels) {
                break;
            }
            const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
            next.resize(static_cast<size_t>(nw) * nh * 4);
            for (int y = 0; y < nh; y++) {
                const int y0 = std::min(y * 2, h - 1), y1 = std::min(y * 2 + 1, h - 1);
                for (int x = 0; x < nw; x++) {
                    const int x0 = std::min(x * 2, w - 1), x1 = std::min(x * 2 + 1, w - 1);
                    for (int c = 0; c < 4; c++) {
                        next[(y * nw + x) * 4 + c] =
                            static_cast<uint8_t>((level[(y0 * w + x0) * 4 + c] + level[(y0 * w + x1) * 4 + c] +
                                                  level[(y1 * w + x0) * 4 + c] + level[(y1 * w + x1) * 4 + c] + 2) /
                                                 4);
                    }
                }
            }
            prev.swap(next);
            level = prev.data();
            w = nw;
            h = nh;
        }
        flush_uploads_if_idle();
        return add_slot(slot);
    }

} // namespace

namespace gfx_bgfx {

    unsigned add_slot(const TargetSlot& t) {
        return add_slot(targets, t, [](const TargetSlot& s) { return bgfx::isValid(s.fb); });
    }

    TextureSlot* texture_slot(unsigned id) {
        return id && id <= textures.size() && bgfx::isValid(textures[id - 1].handle) ? &textures[id - 1] : nullptr;
    }

    uint32_t sampler_flags(const TextureSlot& t) {
        uint32_t f = 0;
        if (t.filter == FILTER_POINT) {
            f |= BGFX_SAMPLER_MIN_POINT | BGFX_SAMPLER_MAG_POINT | BGFX_SAMPLER_MIP_POINT;
        } else if (t.filter == FILTER_BILINEAR) {
            f |= BGFX_SAMPLER_MIP_POINT;
        } // trilinear and anisotropic: bgfx's default linear/linear/linear
        if (t.wrap == WRAP_CLAMP) {
            f |= BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;
        } else if (t.wrap == WRAP_MIRROR) {
            f |= BGFX_SAMPLER_U_MIRROR | BGFX_SAMPLER_V_MIRROR;
        }
        return f;
    }

    void clear_pending_uploads() {
        pending_upload_bytes = 0;
    }

    void shutdown_textures() {
        for (auto& target : targets) {
            destroy_handle(target.fb);
        }
        for (auto& texture : textures) {
            destroy_handle(texture.handle);
        }
        targets.clear();
        textures.clear();
    }

} // namespace gfx_bgfx

RenderTarget load_render_texture(int width, int height) {
    if (width <= 0 || height <= 0 || width > caps->limits.maxTextureSize || height > caps->limits.maxTextureSize) {
        return {};
    }
    constexpr uint64_t depth_flags = BGFX_TEXTURE_RT | BGFX_TEXTURE_RT_WRITE_ONLY;
    bgfx::TextureFormat::Enum depth_format = bgfx::TextureFormat::Count;
    // Vulkan drivers need not support D24S8. Check before creation: bgfx may
    // otherwise substitute a colour format, which cannot serve as depth.
    for (auto format : {bgfx::TextureFormat::D24S8, bgfx::TextureFormat::D32F, bgfx::TextureFormat::D16}) {
        if (bgfx::isTextureValid(0, false, 1, format, depth_flags)) {
            depth_format = format;
            break;
        }
    }
    if (depth_format == bgfx::TextureFormat::Count ||
        !bgfx::isTextureValid(0, false, 1, bgfx::TextureFormat::RGBA8, BGFX_TEXTURE_RT)) {
        spdlog::warn("bgfx: no supported colour/depth render target format");
        return {};
    }
    TargetSlot t;
    t.width = width;
    t.height = height;
    TextureSlot color;
    color.handle = bgfx::createTexture2D(static_cast<uint16_t>(width), static_cast<uint16_t>(height), false, 1,
                                         bgfx::TextureFormat::RGBA8, BGFX_TEXTURE_RT);
    bgfx::TextureHandle depth = bgfx::createTexture2D(static_cast<uint16_t>(width), static_cast<uint16_t>(height),
                                                      false, 1, depth_format, depth_flags);
    if (!bgfx::isValid(color.handle) || !bgfx::isValid(depth)) {
        destroy_handle(color.handle);
        destroy_handle(depth);
        return {};
    }
    bgfx::Attachment att[2];
    att[0].init(color.handle, bgfx::Access::Write, 0, 1, 0, BGFX_ATTACHMENT_NONE);
    att[1].init(depth, bgfx::Access::Write, 0, 1, 0, BGFX_ATTACHMENT_NONE);
    t.fb = bgfx::createFrameBuffer(2, att, false);
    bgfx::destroy(depth); // the framebuffer keeps it alive on success
    if (!bgfx::isValid(t.fb)) {
        bgfx::destroy(color.handle);
        spdlog::warn("bgfx: failed to create {}x{} model framebuffer", width, height);
        return {};
    }
    t.color = add_slot(color);

    RenderTarget rt;
    rt.id = add_slot(t);
    rt.texture.id = t.color;
    rt.texture.width = width;
    rt.texture.height = height;
    rt.texture.mipmaps = 1;
    rt.texture.format = pixel_format::RGBA8;
    return rt;
}

void unload_render_texture(RenderTarget target) {
    if (!target.id || target.id > targets.size() || !bgfx::isValid(targets[target.id - 1].fb)) {
        return;
    }
    TargetSlot& t = targets[target.id - 1];
    destroy_handle(t.fb);
    Texture color;
    color.id = t.color;
    unload_texture(color);
}

// ---- textures -------------------------------------------------------------------------

Texture load_texture_from_image(Image image, bool mipmaps) {
    Texture tex;
    if (!image.data || image.width <= 0 || image.height <= 0) {
        return tex;
    }
    tex.id = upload_texture(image, mipmaps);
    tex.width = image.width;
    tex.height = image.height;
    tex.mipmaps = 1;
    tex.format = image.format;
    if (mipmaps) {
        for (int w = image.width, h = image.height; w > 1 || h > 1; w /= 2, h /= 2) {
            tex.mipmaps++;
        }
    }
    return tex;
}

void unload_texture(Texture tex) {
    if (TextureSlot* t = texture_slot(tex.id)) {
        if (batch_uses_texture(tex.id)) {
            flush();
        }
        destroy_handle(t->handle);
        t->cpu_rgba = std::vector<uint8_t>();
    }
}

int live_texture_count() {
    return bgfx::getStats()->numTextures;
}

bool is_texture_valid(Texture tex) {
    return texture_slot(tex.id) != nullptr;
}

void set_texture_filter(Texture tex, int filter) {
    if (TextureSlot* t = texture_slot(tex.id)) {
        if (t->filter == filter) {
            return;
        }
        if (batch_uses_texture(tex.id)) {
            flush();
        }
        t->filter = filter;
    }
}

void set_texture_wrap(Texture tex, int wrap) {
    if (TextureSlot* t = texture_slot(tex.id)) {
        if (t->wrap == wrap) {
            return;
        }
        if (batch_uses_texture(tex.id)) {
            flush();
        }
        t->wrap = wrap;
    }
}

void update_texture(Texture tex, const void* pixels) {
    TextureSlot* t = texture_slot(tex.id);
    if (!t || !pixels) {
        return;
    }
    if (batch_uses_texture(tex.id)) {
        flush();
    }
    const Rgba8 rgba(Image{const_cast<void*>(pixels), tex.width, tex.height, 1, tex.format});
    bgfx::updateTexture2D(t->handle, 0, 0, 0, 0, static_cast<uint16_t>(tex.width), static_cast<uint16_t>(tex.height),
                          bgfx::copy(rgba->data, static_cast<uint32_t>(rgba.bytes())));
}

void retain_texture_pixels(Texture tex, Image image) {
    TextureSlot* t = texture_slot(tex.id);
    if (!t || !image.data) {
        return;
    }
    const Rgba8 rgba(image);
    const auto* data = static_cast<const uint8_t*>(rgba->data);
    t->cpu_rgba.assign(data, data + rgba.bytes());
}

Image load_image_from_texture(Texture tex) {
    const TextureSlot* t = texture_slot(tex.id);
    if (!t) {
        return {};
    }
    if (!t->cpu_rgba.empty()) {
        Image img = gen_image_color(tex.width, tex.height, Color::BLANK);
        std::memcpy(img.data, t->cpu_rgba.data(), t->cpu_rgba.size());
        return img;
    }
    flush();
    // Blit mip 0 into a CPU-readable copy and run frames until it arrives. Those are FLUSH frames
    // (nothing presented); the game reads textures back while loading (Chara3D recolors).
    bgfx::TextureHandle staging =
        bgfx::createTexture2D(static_cast<uint16_t>(tex.width), static_cast<uint16_t>(tex.height), false, 1,
                              bgfx::TextureFormat::RGBA8, BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK);
    bgfx::TextureRegion dst, src;
    dst.init(staging);
    src.init(t->handle);
    bgfx::blit(pass.view, dst, src);
    Image img = gen_image_color(tex.width, tex.height, Color::BLANK);
    const uint32_t ready = bgfx::read(dst, img.data);
    // With a render thread the frame numbered `ready` finishes only during the next frame() call.
    for (int i = 0; i < 8 && advance_frame(BGFX_FRAME_FLUSH) <= ready; i++) {
    }
    pending_upload_bytes = 0;
    bgfx::destroy(staging);
    return img;
}
