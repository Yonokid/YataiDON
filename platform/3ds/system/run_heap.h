#pragma once

#include <stdbool.h>
#include <stddef.h>

// For blocks that stay while everything around them comes and goes: spread over the common heap they cut its free
// memory into pieces.
#ifdef __cplusplus
extern "C" {
#endif

#define RUN_HEAP_SEGMENTS 16

struct run_segment;
struct run_heap {
    size_t page;       // bytes; a run starts at a multiple of it
    int segment_pages; // at most 65535
    int most_segments; // up to RUN_HEAP_SEGMENTS
    int lock;          // a LightLock
    struct run_segment* segments[RUN_HEAP_SEGMENTS];
};
#define RUN_HEAP(page, segment_pages, most_segments) {page, segment_pages, most_segments, 1, {0}}

// NULL when no segment has a run of that size free and there is no room for another segment.
void* run_heap_take(struct run_heap* heap, size_t bytes);
// False if the block is not from this heap.
bool run_heap_give(struct run_heap* heap, void* block);
// Returns the segments nothing uses to the common heap; bytes returned. Never waits for the lock.
size_t run_heap_trim(struct run_heap* heap);

#ifdef __cplusplus
}
#endif
