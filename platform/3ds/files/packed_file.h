#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <vector>

namespace packed_file {

    // FNV-1a, by which the tables name a file. fnv1a64 in tools/bake_skin.py and tools/stage_content.py has to give the
    // same: else what was packed is not found.
    inline uint64_t fnv1a64(std::string_view text) {
        uint64_t value = 0xCBF29CE484222325ULL;
        for (const char c : text) {
            value = (value ^ static_cast<unsigned char>(c)) * 0x100000001B3ULL;
        }
        return value;
    }

    template<class T>
    bool read_all(std::FILE* file, std::vector<T>& into, size_t count) {
        into.resize(count);
        return count == 0 || std::fread(into.data(), sizeof(T), count, file) == count;
    }

} // namespace packed_file
