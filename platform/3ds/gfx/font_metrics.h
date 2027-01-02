#pragma once

#include <span>

struct Font;

namespace font_metrics {
    void fit_advances(Font& font, std::span<const unsigned char> ttf, float layout_font_size, float layout_spacing,
                      float scale);
} // namespace font_metrics
