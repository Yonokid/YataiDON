#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "sha256.h"

// Turns the skin package into an image while it still comes in. Every part on the card is noted in
// <folder>/skin.part.txt, so that a download cut off at any point goes on with the part it was at.
class SkinUnpacker {
public:
    SkinUnpacker(std::string folder, int format);
    ~SkinUnpacker();
    SkinUnpacker(const SkinUnpacker&) = delete;
    SkinUnpacker& operator=(const SkinUnpacker&) = delete;

    enum class State {
        MORE,  // needs what comes next in the package
        MOVED, // parts of this package are on the card already: go on with what is at next()
        DONE,  // the image is there, under image_path()
        FAILED // error() says why, and trying again with the same package will not help
    };
    State feed(const char* data, size_t size);
    // Where in the zip to start reading, at first and after the source broke off.
    uint64_t next() const { return entry_at; }

    State describe(std::string_view json);
    std::string image_name() const;
    State feed_image(const char* data, size_t size);

    void begin_again();

    uint64_t image_bytes() const { return written; }
    uint64_t image_size() const { return size; }
    const std::string& image_path() const { return path; }
    size_t parts() const { return parts_done; }
    const std::string& error() const { return reason; }

private:
    struct Inflater;
    enum class Entry {
        OTHER,
        ABOUT,
        PART
    };

    State fail(std::string why);
    bool take_header();
    State take_data(const char* data, size_t length);
    State end_entry();
    State read_about();
    State go_on_or_start();
    bool output(const char* data, size_t length);
    bool write_image(const char* data, size_t length);
    State end_part();
    void note_part();

    const std::string folder;
    const int format;
    std::string path, reason, sha256;
    uint64_t size = 0, part_size = 0, written = 0;
    size_t parts_done = 0;
    Sha256 hash, hash_of_parts;
    int image = -1;

    uint64_t entry_at = 0;
    std::string header;
    bool in_data = false;
    Entry entry = Entry::OTHER;
    bool deflated = false;
    uint32_t crc = 0, stored = 0, unpacked = 0;
    uint32_t taken = 0, given = 0, crc_so_far = 0;
    std::string about;
    std::unique_ptr<Inflater> inflater;
};
