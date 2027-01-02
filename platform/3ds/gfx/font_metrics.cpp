// Small fonts' own advances, cut to whole pixels, make lines about a tenth short. Each glyph of a label's font gets the
// advance it has in the layout instead, scaled and rounded. Fonts the game measures with stay as loaded, so lines break
// where they do on a desktop.

#include "font_metrics.h"

#include <algorithm>
#include <cmath>

#include "../../../src/libs/gfx/gfx_types.h"

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <stb_truetype.h>

void font_metrics::fit_advances(Font& font, std::span<const unsigned char> ttf, float layout_font_size,
                                float layout_spacing, float scale) {
    stbtt_fontinfo info{};
    if (font.glyphs == nullptr || font.glyphCount <= 0 || layout_font_size <= 0.0f || ttf.empty() ||
        !stbtt_InitFont(&info, ttf.data(), 0)) {
        return;
    }
    const float layout_scale = stbtt_ScaleForPixelHeight(&info, layout_font_size);
    const int spacing = static_cast<int>(layout_spacing);
    for (int i = 0; i < font.glyphCount; i++) {
        GlyphInfo& glyph = font.glyphs[i];
        // A character the font lacks is drawn with another's glyph and keeps the advance it came with.
        if (stbtt_FindGlyphIndex(&info, glyph.value) <= 0) {
            continue;
        }
        int units = 0;
        stbtt_GetCodepointHMetrics(&info, glyph.value, &units, nullptr);
        const int layout_advance = static_cast<int>(static_cast<float>(units) * layout_scale);
        if (layout_advance <= 0) {
            continue; // placed by its picture's width
        }
        glyph.advanceX =
            std::max(1, static_cast<int>(std::lround(static_cast<float>(layout_advance + spacing) * scale)));
    }
}
