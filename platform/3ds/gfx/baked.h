#pragma once

#include <cstdint>
#include <span>

#include "../../../src/libs/gfx/gfx_types.h"

// Skin pictures converted at build time (tools/bake_skin.py). The game's image functions are redirected here at link
// time (--wrap, see CMakeLists.txt): load_image returns a one-pixel stand-in, which load_texture_from_image recognises.
// Anything else is decoded as usual.
namespace baked {

    constexpr uint32_t NO_PAGE = 0xFFFFFFFF;

    struct Entry {
        uint64_t hash;
        uint16_t logical_w, logical_h;                   // the picture's size in the skin; the game lays out by it
        uint16_t full_w, full_h;                         // its size at console scale, before trimming
        uint16_t trim_x, trim_y, trim_w, trim_h;         // the part that was kept, in console-scale pixels
        uint16_t page_x, page_y;                         // where that part sits in its page
        uint32_t page;                                   // NO_PAGE: nothing to draw
        uint16_t border_x, border_y, border_w, border_h; // box of the non-transparent pixels, in skin pixels
    };
    static_assert(sizeof(Entry) == 40);

    constexpr uint16_t PAGE_FORMAT_MASK = 0x00FF;
    constexpr uint16_t PAGE_RGBA8 = 0;       // colour multiplied by alpha
    constexpr uint16_t PAGE_ETC1 = 1;        // colour itself, opaque
    constexpr uint16_t PAGE_ETC1A4 = 2;      // colour itself, 4-bit alpha
    constexpr uint16_t PAGE_LAZY = 0x0100;   // rarely needed: read at its first draw, not when its pictures load
    constexpr uint16_t PAGE_PACKED = 0x0200; // LZ4 in the pack, see page_unpack.h

    struct Page {
        uint16_t pack, width, height, format;
        uint32_t offset, stored; // in the pack
        uint32_t bytes;          // of pixels
    };
    static_assert(sizeof(Page) == 20);

    constexpr int MOST_PIECES = 4;
    struct Outline {
        uint16_t entry;
        uint16_t x, y, w, h; // the frame, in skin pixels
        uint8_t corners;     // 3 to 8
        uint8_t unused;
        uint8_t at[8][2]; // x and y in 255ths of what is stored of the frame, in order round the shape
    };
    static_assert(sizeof(Outline) == 28);

    struct Manifest;

    struct Found {
        const Manifest* manifest = nullptr;
        const Entry* entry = nullptr;
        explicit operator bool() const { return entry != nullptr; }
    };

    Found find(const char* path);
    Found of_image(const Image& image);

    std::span<const Outline> outlines(const Found& found);
    const Page& page(const Manifest& manifest, uint32_t index);
    uint64_t page_key(const Manifest& manifest, uint32_t index);
    // Reads a page's pixels (page.bytes of them) into `target`. texture_mutex held (it also guards the pack files'
    // shared position and the buffer for packed bytes). False: said why in the log, `target` holds anything.
    bool read_page(const Manifest& manifest, uint32_t index, void* target);

} // namespace baked
