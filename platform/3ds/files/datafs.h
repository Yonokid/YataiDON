#pragma once

#include <string>
#include <string_view>

// One device, "data:", that shows the SD data folder laid over the title's RomFS. Everything written goes to the SD
// folder.
namespace datafs {

    inline constexpr const char* SD_ROOT = "sdmc:/3ds/YataiDON";
    inline constexpr const char* ROOT = "data:/";

    // RomFS must be mounted already.
    bool mount();

    std::string in_build(std::string_view path);
    void use_skin_image(bool mounted);

    bool card_may_have(const char* path);

    struct Counters {
        unsigned sd_opens;
        unsigned rom_opens;
        unsigned sd_writes;
        unsigned lookups_skipped;
        unsigned stats;
        unsigned dir_opens;
        unsigned dir_entries;
    };
    Counters counters();

} // namespace datafs
