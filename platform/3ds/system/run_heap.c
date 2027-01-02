#include "run_heap.h"

#include <stdint.h>
#include <stdlib.h>

#ifdef __3DS__
#include <3ds.h>
#define LIGHT_LOCK(heap) ((LightLock*)(void*)&(heap)->lock) // an s32, which is a long here
#define LOCK(heap) LightLock_Lock(LIGHT_LOCK(heap))
#define TRY_LOCK(heap) (LightLock_TryLock(LIGHT_LOCK(heap)) == 0)
#define UNLOCK(heap) LightLock_Unlock(LIGHT_LOCK(heap))
_Static_assert(sizeof(LightLock) == sizeof(int), "run_heap.lock is a LightLock, open at 1");
#else // the host test
#define LOCK(heap) ((void)(heap))
#define TRY_LOCK(heap) ((void)(heap), true)
#define UNLOCK(heap) ((void)(heap))
#endif

struct run_segment {
    char* pages;
    int used;
    int first_free;
    // A run's length at its first page, 0 at a free one. The other pages of a run are never looked at.
    uint16_t run[];
};

static void* take_from(const struct run_heap* heap, struct run_segment* segment, int wanted) {
    if (heap->segment_pages - segment->used < wanted) {
        return NULL;
    }
    int first_free = -1;
    for (int i = segment->first_free; i < heap->segment_pages;) {
        if (segment->run[i] > 0) {
            i += segment->run[i];
            continue;
        }
        if (first_free < 0) {
            first_free = i;
        }
        int end = i + 1;
        while (end < heap->segment_pages && end - i < wanted && segment->run[end] == 0) {
            end++;
        }
        if (end - i == wanted) {
            segment->run[i] = (uint16_t)wanted;
            segment->used += wanted;
            segment->first_free = first_free == i ? end : first_free;
            return segment->pages + (size_t)i * heap->page;
        }
        i = end;
    }
    return NULL;
}

void* run_heap_take(struct run_heap* heap, size_t bytes) {
    const size_t pages = bytes == 0 ? 1 : (bytes + heap->page - 1) / heap->page;
    if (pages > (size_t)heap->segment_pages) {
        return NULL;
    }
    void* block = NULL;
    LOCK(heap);
    for (int i = 0; !block && i < heap->most_segments; i++) {
        if (!heap->segments[i]) {
            struct run_segment* made =
                calloc(1, sizeof(struct run_segment) + (size_t)heap->segment_pages * sizeof(uint16_t));
            if (made) {
                made->pages = aligned_alloc(heap->page, (size_t)heap->segment_pages * heap->page);
            }
            if (!made || !made->pages) {
                free(made);
                break;
            }
            heap->segments[i] = made;
        }
        block = take_from(heap, heap->segments[i], (int)pages);
    }
    UNLOCK(heap);
    return block;
}

bool run_heap_give(struct run_heap* heap, void* block) {
    bool given = false;
    LOCK(heap);
    for (int i = 0; !given && i < heap->most_segments; i++) {
        struct run_segment* segment = heap->segments[i];
        const uintptr_t offset = segment ? (uintptr_t)block - (uintptr_t)segment->pages : UINTPTR_MAX;
        if (offset < (size_t)heap->segment_pages * heap->page) {
            const int first = (int)(offset / heap->page), length = segment->run[first];
            for (int page = first; page < first + length; page++) {
                segment->run[page] = 0;
            }
            segment->used -= length;
            if (first < segment->first_free) {
                segment->first_free = first;
            }
            given = true;
        }
    }
    UNLOCK(heap);
    return given;
}

size_t run_heap_trim(struct run_heap* heap) {
    size_t freed = 0;
    if (!TRY_LOCK(heap)) {
        return 0;
    }
    for (int i = 0; i < heap->most_segments; i++) {
        struct run_segment* segment = heap->segments[i];
        if (segment && segment->used == 0) {
            heap->segments[i] = NULL;
            free(segment->pages);
            free(segment);
            freed += (size_t)heap->segment_pages * heap->page;
        }
    }
    UNLOCK(heap);
    return freed;
}
