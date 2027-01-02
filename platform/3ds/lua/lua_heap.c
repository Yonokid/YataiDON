#include "lua_heap.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../system/run_heap.h"

#define GRAIN 8
#define LARGEST 256
#define SIZES (LARGEST / GRAIN)
// A slab starts at a multiple of SLAB_ALIGN, so that a block's address leads to its slab. It ends a little before the
// next one, where malloc keeps its own words, or every second one would be lost between two.
#define SLAB_ALIGN 8192
#define SLAB_BYTES (SLAB_ALIGN - 32)

struct block {
    struct block* next;
};

struct slab {
    struct slab *next, *previous;
    struct block* free;
    uint16_t used;  // blocks handed out
    uint16_t fresh; // blocks never handed out yet, the last ones of the slab
    uint16_t room;  // blocks in all
    uint16_t bytes; // of a block
};
#define FIRST_BLOCK ((sizeof(struct slab) + GRAIN - 1) / GRAIN * GRAIN)

struct lua_heap {
    struct slab* with_room[SIZES];
};

// Kept away from the common heap, which 8 kB pieces would cut up.
static struct run_heap slabs = RUN_HEAP(SLAB_ALIGN, 64, RUN_HEAP_SEGMENTS);

static struct slab* get_slab(void) {
    struct slab* slab = run_heap_take(&slabs, SLAB_BYTES);
    return slab ? slab : aligned_alloc(SLAB_ALIGN, SLAB_BYTES);
}

static void drop_slab(struct slab* slab) {
    if (!run_heap_give(&slabs, slab)) {
        free(slab);
    }
}

static struct slab* slab_of(void* block) {
    return (struct slab*)((uintptr_t)block & ~(uintptr_t)(SLAB_ALIGN - 1));
}

static void link_slab(struct slab** list, struct slab* slab) {
    slab->previous = NULL;
    slab->next = *list;
    if (*list) {
        (*list)->previous = slab;
    }
    *list = slab;
}

static void unlink_slab(struct slab** list, struct slab* slab) {
    if (slab->previous) {
        slab->previous->next = slab->next;
    } else {
        *list = slab->next;
    }
    if (slab->next) {
        slab->next->previous = slab->previous;
    }
}

static void* take(struct lua_heap* heap, size_t size) {
    struct slab** list = &heap->with_room[(size - 1) / GRAIN];
    struct slab* slab = *list;
    if (!slab) {
        slab = get_slab();
        if (!slab) {
            return NULL; // Lua collects and asks again
        }
        slab->bytes = (uint16_t)((size + GRAIN - 1) / GRAIN * GRAIN);
        slab->room = slab->fresh = (uint16_t)((SLAB_BYTES - FIRST_BLOCK) / slab->bytes);
        slab->used = 0;
        slab->free = NULL;
        link_slab(list, slab);
    }
    void* block = slab->free;
    if (block) {
        slab->free = slab->free->next;
    } else {
        block = (char*)slab + FIRST_BLOCK + (size_t)(slab->room - slab->fresh) * slab->bytes;
        slab->fresh--;
    }
    if (++slab->used == slab->room) {
        unlink_slab(list, slab);
    }
    return block;
}

static void give_back(struct lua_heap* heap, void* memory) {
    struct slab* slab = slab_of(memory);
    struct slab** list = &heap->with_room[slab->bytes / GRAIN - 1];
    struct block* block = memory;
    block->next = slab->free;
    slab->free = block;
    if (slab->used-- == slab->room) {
        link_slab(list, slab);
    }
    // The last slab with room stays, or a block that comes and goes would fetch and return it each time.
    if (slab->used == 0 && (slab->next || slab->previous)) {
        unlink_slab(list, slab);
        drop_slab(slab);
    }
}

struct lua_heap* lua_heap_open(void) {
    return calloc(1, sizeof(struct lua_heap));
}

void lua_heap_close(struct lua_heap* heap) {
    for (int i = 0; heap && i < SIZES; i++) {
        while (heap->with_room[i]) {
            struct slab* slab = heap->with_room[i];
            heap->with_room[i] = slab->next;
            drop_slab(slab);
        }
    }
    free(heap);
}

void* lua_heap_alloc(void* opaque, void* block, size_t old_size, size_t new_size) {
    struct lua_heap* heap = opaque;
    if (!block) {
        old_size = 0; // Lua passes the kind of object here
    }
    const int was_small = old_size > 0 && old_size <= LARGEST, is_small = new_size > 0 && new_size <= LARGEST;
    if (new_size == 0) {
        if (was_small) {
            give_back(heap, block);
        } else {
            free(block);
        }
        return NULL;
    }
    if (!was_small && !is_small) {
        return realloc(block, new_size);
    }
    if (was_small && is_small && (old_size - 1) / GRAIN == (new_size - 1) / GRAIN) {
        return block;
    }
    void* moved = is_small ? take(heap, new_size) : malloc(new_size);
    if (!moved) {
        return NULL; // Lua collects and asks again
    }
    if (block) {
        memcpy(moved, block, old_size < new_size ? old_size : new_size);
        if (was_small) {
            give_back(heap, block);
        } else {
            free(block);
        }
    }
    return moved;
}

size_t lua_heap_trim(void) {
    return run_heap_trim(&slabs);
}
