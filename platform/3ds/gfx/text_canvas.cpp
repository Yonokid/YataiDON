#include "text_canvas.h"

#include <3ds.h>
#include <algorithm>
#include <cmath>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <stb_truetype.h>

extern const unsigned char default_font_ttf_data[]; // ASCII, and what the onboarding screen says (subset_font.py)

namespace {
    const stbtt_fontinfo& font() {
        static const stbtt_fontinfo info = [] {
            stbtt_fontinfo opened{};
            stbtt_InitFont(&opened, default_font_ttf_data, 0);
            return opened;
        }();
        return info;
    }

    // `text` is UTF-8 and has to end in a zero somewhere.
    int next_letter(std::string_view& text) {
        uint32_t code = 0;
        const ssize_t used = decode_utf8(&code, reinterpret_cast<const uint8_t*>(text.data()));
        text.remove_prefix(used < 1 ? 1 : std::min(static_cast<size_t>(used), text.size()));
        return used < 1 ? '?' : static_cast<int>(code);
    }
} // namespace

TextCanvas::TextCanvas() : pixels(WIDTH * HEIGHT) {}

void TextCanvas::clear(Color color) {
    std::ranges::fill(pixels, color);
}

void TextCanvas::fill(int x, int y, int width, int height, Color color) {
    const int right = std::min(x + width, WIDTH), bottom = std::min(y + height, HEIGHT);
    for (int row = std::max(y, 0); row < bottom; row++) {
        for (int column = std::max(x, 0); column < right; column++) {
            pixels[row * WIDTH + column] = color;
        }
    }
}

int TextCanvas::line(std::string_view text, int x, int y, float size, Color color) {
    const float scale = stbtt_ScaleForPixelHeight(&font(), size);
    int ascent = 0;
    stbtt_GetFontVMetrics(&font(), &ascent, nullptr, nullptr);
    const int baseline = y + static_cast<int>(std::lround(static_cast<float>(ascent) * scale));
    float at = static_cast<float>(x);
    std::vector<unsigned char> glyph;
    while (!text.empty()) {
        const int code = next_letter(text);
        const float whole = std::floor(at), shift = at - whole;
        int left = 0, top = 0, right = 0, bottom = 0;
        stbtt_GetCodepointBitmapBoxSubpixel(&font(), code, scale, scale, shift, 0, &left, &top, &right, &bottom);
        const int width = right - left, height = bottom - top;
        if (width > 0 && height > 0) {
            glyph.assign(static_cast<size_t>(width) * height, 0);
            stbtt_MakeCodepointBitmapSubpixel(&font(), glyph.data(), width, height, width, scale, scale, shift, 0,
                                              code);
            for (int i = 0; i < width * height; i++) {
                const int px = static_cast<int>(whole) + left + i % width, py = baseline + top + i / width;
                if (px < 0 || px >= WIDTH || py < 0 || py >= HEIGHT) {
                    continue;
                }
                Color& below = pixels[py * WIDTH + px];
                const auto mixed = [cover = glyph[i]](uint8_t from, uint8_t to) {
                    return static_cast<uint8_t>(from + (to - from) * cover / 255);
                };
                below = {mixed(below.r, color.r), mixed(below.g, color.g), mixed(below.b, color.b)};
            }
        }
        int advance = 0;
        stbtt_GetCodepointHMetrics(&font(), code, &advance, nullptr);
        at += static_cast<float>(advance) * scale;
    }
    return static_cast<int>(std::ceil(at));
}

int TextCanvas::width_of(std::string_view text, float size) const {
    int width = 0;
    while (!text.empty()) {
        int advance = 0;
        stbtt_GetCodepointHMetrics(&font(), next_letter(text), &advance, nullptr);
        width += advance;
    }
    return static_cast<int>(std::ceil(static_cast<float>(width) * stbtt_ScaleForPixelHeight(&font(), size)));
}

int TextCanvas::centred(std::string_view text, int y, float size, Color color, int width) {
    while (!text.empty()) {
        size_t end = text.size();
        while (end > 0 && width_of(text.substr(0, end), size) > width) {
            const size_t space = text.rfind(' ', end - 1);
            end = space == std::string_view::npos || space == 0 ? 0 : space;
        }
        if (end == 0) {
            end = 1;
            while (end < text.size() && width_of(text.substr(0, end + 1), size) <= width) {
                end++;
            }
        }
        const std::string_view part = text.substr(0, end);
        line(part, (WIDTH - width_of(part, size)) / 2, y, size, color);
        y += static_cast<int>(size * 1.25F);
        text.remove_prefix(end);
        text.remove_prefix(std::min(text.find_first_not_of(' '), text.size()));
    }
    return y;
}

void TextCanvas::show() const {
    u8* const screen = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, nullptr, nullptr); // BGR8, by columns from the bottom up
    for (int x = 0; x < WIDTH; x++) {
        u8* to = screen + static_cast<size_t>(x) * HEIGHT * 3;
        for (int y = HEIGHT - 1; y >= 0; y--, to += 3) {
            const Color& from = pixels[y * WIDTH + x];
            to[0] = from.b;
            to[1] = from.g;
            to[2] = from.r;
        }
    }
    gfxFlushBuffers();
    gfxSwapBuffers();
}
