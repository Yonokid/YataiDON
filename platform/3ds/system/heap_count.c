// Counted as blocks come and go (--wrap for newlib's reentrant allocation functions). mallinfo walks the whole heap
// under the allocator's lock, which costs a frame each time.
#include "heap_count.h"

#include <3ds.h>
#include <malloc.h>
#include <reent.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

#include "threads.h"

void* __real__malloc_r(struct _reent* r, size_t size);
void __real__free_r(struct _reent* r, void* block);
void* __real__realloc_r(struct _reent* r, void* block, size_t size);
void* __real__memalign_r(struct _reent* r, size_t alignment, size_t size);
void* __real__calloc_r(struct _reent* r, size_t count, size_t size);

static atomic_long in_use;
// Only the outermost call on a thread counts: _realloc_r and _memalign_r allocate and free through _malloc_r and
// _free_r themselves, _malloc_r frees the heap's old top on growth, and calloc is _malloc_r inside.
static _Thread_local int depth;

static void add(long bytes) {
    atomic_fetch_add_explicit(&in_use, bytes, memory_order_relaxed);
}
static void add_block(const void* block) {
    add((long)malloc_usable_size((void*)block));
}
// A failed allocation first gets back the memory caches hold and is tried once more.
static _Thread_local int freeing;

// The caches' blocks are freed as outermost calls, so the count goes down with them.
static size_t free_caches_counted(void) {
    const int saved_depth = depth;
    freeing = 1;
    depth = 0;
    const size_t freed = yataidon_3ds_free_caches();
    depth = saved_depth;
    freeing = 0;
    return freed;
}

// libctru's allocator of linear memory has no lock, and several threads use it. Linked with --wrap.
static LightLock linear_lock = 1; // open, as LightLock_Init leaves it
void* __real_linearAlloc(size_t size);
void* __real_linearMemAlign(size_t size, size_t alignment);
void __real_linearFree(void* memory);
u32 __real_linearSpaceFree(void);
void* __wrap_linearAlloc(size_t size) {
    LightLock_Lock(&linear_lock);
    void* memory = __real_linearAlloc(size);
    LightLock_Unlock(&linear_lock);
    return memory;
}
void* __wrap_linearMemAlign(size_t size, size_t alignment) {
    LightLock_Lock(&linear_lock);
    void* memory = __real_linearMemAlign(size, alignment);
    LightLock_Unlock(&linear_lock);
    return memory;
}
void __wrap_linearFree(void* memory) {
    LightLock_Lock(&linear_lock);
    __real_linearFree(memory);
    LightLock_Unlock(&linear_lock);
}
u32 __wrap_linearSpaceFree(void) {
    LightLock_Lock(&linear_lock);
    const u32 bytes = __real_linearSpaceFree();
    LightLock_Unlock(&linear_lock);
    return bytes;
}

// What the heap has no block for is taken from linear memory: after hours the heap is in small pieces. Small blocks
// stay out, as linear memory rounds each up to 128 bytes, unless they would be refused. The smallest never: linearAlloc
// takes such for its own lists while it holds the lock.
enum {
    BORROW_MIN = 4096,
    LAST_RESORT_MIN = 257,
    LINEAR_TO_SPARE = 6 << 20
};
extern u32 __ctru_linear_heap;
extern u32 __ctru_linear_heap_size;
static int is_linear(const void* block) {
    return (u32)block - __ctru_linear_heap < __ctru_linear_heap_size;
}
static size_t linear_size(void* block) {
    LightLock_Lock(&linear_lock);
    const size_t bytes = linearGetSize(block);
    LightLock_Unlock(&linear_lock);
    return bytes;
}
// newlib's calloc clears as much as the heap's own header in front of the block says, so it must not be given a block
// that has none: it asks itself, and borrows here afterwards.
static _Thread_local int in_calloc;
static void* borrow(size_t alignment, size_t size, size_t keep) {
    if (in_calloc || size < (keep > 0 ? BORROW_MIN : LAST_RESORT_MIN) ||
        (keep > 0 && __wrap_linearSpaceFree() < size + keep)) {
        return NULL;
    }
    return __wrap_linearMemAlign(size, alignment > 128 ? alignment : 128);
}
void* __wrap__malloc_r(struct _reent* r, size_t size) {
    depth++;
    void* block = __real__malloc_r(r, size);
    if (block == NULL && size > 0 && depth == 1 && !freeing) {
        void* linear = borrow(0, size, LINEAR_TO_SPARE);
        if (linear == NULL && free_caches_counted() > 0) {
            block = __real__malloc_r(r, size);
        }
        if (linear == NULL && block == NULL) {
            linear = borrow(0, size, 0);
        }
        if (linear != NULL) {
            depth--;
            return linear; // not the heap's, so not counted
        }
    }
    if (--depth == 0 && block != NULL) {
        add_block(block);
    }
    return block;
}

void* __wrap__calloc_r(struct _reent* r, size_t count, size_t size) {
    in_calloc++;
    void* block = __real__calloc_r(r, count, size);
    in_calloc--;
    size_t bytes = 0;
    if (block == NULL && !freeing && !__builtin_mul_overflow(count, size, &bytes)) {
        block = borrow(0, bytes, 0);
        if (block != NULL) {
            memset(block, 0, bytes);
        }
    }
    return block;
}

void __wrap__free_r(struct _reent* r, void* block) {
    if (yataidon_3ds_give_stack(block)) {
        return;
    }
    if (is_linear(block)) {
        __wrap_linearFree(block);
        return;
    }
    if (depth == 0 && block != NULL) {
        add(-(long)malloc_usable_size(block));
    }
    depth++;
    __real__free_r(r, block);
    depth--;
}

void* __wrap__realloc_r(struct _reent* r, void* block, size_t size) {
    if (is_linear(block)) {
        const size_t had = linear_size(block);
        if (size > 0 && size <= had && size >= had / 2) {
            return block;
        }
        void* other = size > 0 ? __wrap__malloc_r(r, size) : NULL;
        if (other != NULL) {
            memcpy(other, block, size < had ? size : had);
        }
        if (other != NULL || size == 0) {
            __wrap_linearFree(block);
        }
        return other;
    }
    const long before = depth == 0 && block != NULL ? (long)malloc_usable_size(block) : 0;
    if (before > 0) {
        add(-before); // first: the moment it is free another thread may get it
    }
    depth++;
    void* moved = __real__realloc_r(r, block, size);
    if (moved == NULL && size > 0 && depth == 1 && !freeing) {
        void* linear = borrow(0, size, LINEAR_TO_SPARE);
        if (linear == NULL && free_caches_counted() > 0) {
            moved = __real__realloc_r(r, block, size);
        }
        if (linear == NULL && moved == NULL) {
            linear = borrow(0, size, 0);
        }
        if (linear != NULL) {
            depth--;
            if (block != NULL) {
                const size_t had = malloc_usable_size(block);
                memcpy(linear, block, size < had ? size : had);
                depth++; // it is not counted any more
                __wrap__free_r(r, block);
                depth--;
            }
            return linear;
        }
    }
    if (--depth == 0) {
        if (moved != NULL) {
            add_block(moved);
        } else if (size > 0 && before > 0) {
            add_block(block); // it stays
        }
    }
    return moved;
}

void* __wrap__memalign_r(struct _reent* r, size_t alignment, size_t size) {
    void* const stack = depth == 0 ? yataidon_3ds_take_stack(alignment, size) : NULL;
    if (stack != NULL) {
        return stack; // counted when the pool was made
    }
    depth++;
    void* block = __real__memalign_r(r, alignment, size);
    if (block == NULL && size > 0 && depth == 1 && !freeing) {
        void* linear = borrow(alignment, size, LINEAR_TO_SPARE);
        if (linear == NULL && free_caches_counted() > 0) {
            block = __real__memalign_r(r, alignment, size);
        }
        if (linear == NULL && block == NULL) {
            linear = borrow(alignment, size, 0);
        }
        if (linear != NULL) {
            depth--;
            return linear;
        }
    }
    if (--depth == 0 && block != NULL) {
        add_block(block);
    }
    return block;
}

size_t yataidon_3ds_heap_in_use(void) {
    const long bytes = atomic_load_explicit(&in_use, memory_order_relaxed);
    return bytes > 0 ? (size_t)bytes : 0;
}
