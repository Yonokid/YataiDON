#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

// A child skin's picture names come from a table (Skins/<skin>/Baked/names.bin, tools/stage_content.py) instead of
// empty files in RomFS, whose names would stay in memory: some 350 KB.
namespace picture_names {

    struct Skin;

    struct Folder {
        std::shared_ptr<const Skin> skin;
        uint32_t first = 0, count = 0;
        explicit operator bool() const { return skin != nullptr; }
    };
    struct Entry {
        const char* name; // lives as long as the Folder's skin
        bool folder;
    };

    Folder folder(std::string_view path);
    Entry entry(const Folder& folder, uint32_t index);
    enum class Kind {
        NOTHING,
        PICTURE,
        FOLDER
    };
    Kind find(std::string_view path);

} // namespace picture_names
