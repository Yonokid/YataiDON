#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

// One pixel of an ETC1 or ETC1A4 texture in the 3DS GPU's layout, as tex3ds writes it (bake_skin.py): 8x8 tiles
// row by row from the picture's top, four 4x4 blocks in each (top left, top right, bottom left, bottom right),
// each block a standard ETC1 word stored as a little-endian 64-bit number; ETC1A4 puts 8 bytes of alpha before
// each block, four bits a pixel. Inside a block pixels are numbered down each column (index = x * 4 + y).
// Checked against tex3ds' own decoded preview (identical pixels).
//
// Returns the colour itself (as stored) and alpha, packed R << 24 | G << 16 | B << 8 | A.
namespace etc1 {

    inline uint32_t pixel(const void* data, int texture_width, bool with_alpha, int x, int y) {
        static constexpr int MODIFIERS[8][2] = {{2, 8},   {5, 17},  {9, 29},   {13, 42},
                                                {18, 60}, {24, 80}, {33, 106}, {47, 183}};
        const int tile = (y >> 3) * (texture_width >> 3) + (x >> 3);
        const int block = ((y >> 2) & 1) * 2 + ((x >> 2) & 1);
        const int block_bytes = with_alpha ? 16 : 8;
        const auto* bytes = static_cast<const uint8_t*>(data) + (static_cast<size_t>(tile) * 4 + block) * block_bytes;
        const int bx = x & 3, by = y & 3, index = bx * 4 + by;
        uint32_t alpha = 255;
        if (with_alpha) {
            uint64_t alphas = 0;
            std::memcpy(&alphas, bytes, 8);
            alpha = static_cast<uint32_t>((alphas >> (4 * index)) & 15) * 17;
            bytes += 8;
        }
        uint64_t word = 0;
        std::memcpy(&word, bytes, 8);
        const bool differential = (word >> 33) & 1;
        const bool flipped = (word >> 32) & 1;
        const bool second = flipped ? by >= 2 : bx >= 2;
        const int table = static_cast<int>((word >> (second ? 34 : 37)) & 7);
        const int selector = static_cast<int>(((word >> (16 + index)) & 1) << 1 | ((word >> index) & 1));
        const int modifier = (selector & 2) ? -MODIFIERS[table][selector & 1] : MODIFIERS[table][selector & 1];
        uint32_t out = alpha;
        for (int channel = 0; channel < 3; channel++) {
            int base;
            if (differential) {
                int value = static_cast<int>((word >> (59 - 8 * channel)) & 31);
                if (second) {
                    const int delta = static_cast<int>((word >> (56 - 8 * channel)) & 7);
                    value = (value + (delta >= 4 ? delta - 8 : delta)) & 31;
                }
                base = value << 3 | value >> 2;
            } else {
                base = static_cast<int>((word >> ((second ? 56 : 60) - 8 * channel)) & 15) * 17;
            }
            out |= static_cast<uint32_t>(std::clamp(base + modifier, 0, 255)) << (24 - 8 * channel);
        }
        return out;
    }

} // namespace etc1
