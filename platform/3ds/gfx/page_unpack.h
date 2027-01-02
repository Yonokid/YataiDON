#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <lz4.h>

// A packed page is a row of PAGE_BLOCK blocks (the last may be shorter), each packed with LZ4 and led by its packed
// size (u32).
namespace baked {

    constexpr uint32_t PAGE_BLOCK = 128 * 1024; // unpacked; bake_skin.py has the same number
    // One read, and the buffer for packed bytes. The baker leaves a page plain if one of its blocks, with its size in
    // front, would not fit. One long read would keep every other reader of the card waiting, the sound among them.
    constexpr uint32_t PAGE_READ = 128 * 1024;

    enum class PageRead {
        DONE,
        READ_FAILED,
        DAMAGED
    };

    // `read(target, bytes)` delivers the next bytes of the page's `stored` ones, all of them or false. Writes `bytes`
    // to `target` and never past them, whatever the pack holds. `input` has PAGE_READ bytes; a plain page does without.
    template<class Read>
    PageRead load_page(Read&& read, bool packed, uint32_t stored, char* target, uint32_t bytes, char* input) {
        if (!packed) {
            if (stored != bytes) {
                return PageRead::DAMAGED;
            }
            for (uint32_t done = 0; done < bytes;) {
                const uint32_t piece = std::min(bytes - done, PAGE_READ);
                if (!read(target + done, piece)) {
                    return PageRead::READ_FAILED;
                }
                done += piece;
            }
            return PageRead::DONE;
        }
        uint32_t left = stored;
        uint32_t next = 0, filled = 0;
        const auto have = [&](uint32_t wanted) {
            const uint32_t waiting = filled - next;
            if (waiting >= wanted) {
                return PageRead::DONE;
            }
            if (wanted > PAGE_READ || wanted - waiting > left) {
                return PageRead::DAMAGED;
            }
            std::memmove(input, input + next, waiting);
            const uint32_t piece = std::min(PAGE_READ - waiting, left);
            next = 0;
            filled = waiting + piece;
            left -= piece;
            return read(input + waiting, piece) ? PageRead::DONE : PageRead::READ_FAILED;
        };
        for (uint32_t done = 0; done < bytes;) {
            uint32_t size = 0;
            if (const PageRead result = have(sizeof(size)); result != PageRead::DONE) {
                return result;
            }
            std::memcpy(&size, input + next, sizeof(size));
            next += sizeof(size);
            if (const PageRead result = have(size); result != PageRead::DONE) {
                return result;
            }
            const uint32_t block = std::min(bytes - done, PAGE_BLOCK);
            if (LZ4_decompress_safe(input + next, target + done, static_cast<int>(size), static_cast<int>(block)) !=
                static_cast<int>(block)) {
                return PageRead::DAMAGED;
            }
            next += size;
            done += block;
        }
        return left == 0 && next == filled ? PageRead::DONE : PageRead::DAMAGED;
    }

} // namespace baked
