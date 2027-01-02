#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

class TextCanvas {
public:
    static constexpr int WIDTH = 400, HEIGHT = 240;

    struct Color {
        uint8_t r, g, b;
    };

    TextCanvas();

    void clear(Color color);
    void fill(int x, int y, int width, int height, Color color);
    // `y` is the top of the line. Returns the x after the last letter.
    int line(std::string_view text, int x, int y, float size, Color color);
    int width_of(std::string_view text, float size) const;
    // Returns the y below the last line.
    int centred(std::string_view text, int y, float size, Color color, int width = WIDTH - 40);

    void show() const;

private:
    std::vector<Color> pixels; // by rows
};
