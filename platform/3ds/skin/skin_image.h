#pragma once

#include <string>

// The skins as one RomFS image on the card, mounted as "skin:" and laid under the card by datafs.cpp.
namespace skin_image {

    extern const int FORMAT;
    extern const int REVISION;

    enum class Found {
        NOTHING,
        OLDER,
        CURRENT
    };
    Found mount();
    void unmount();

    // Takes the images off the card that this build does not want: those of another format, which it cannot read, and
    // with `all_but_mounted` those that are older than the one in use.
    void clean_up(bool all_but_mounted);

} // namespace skin_image
