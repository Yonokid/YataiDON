#pragma once

#include <stddef.h>

// Slabs for a Lua state's small blocks: newlib's allocator takes up to 100 us each once the heap is in pieces. A state
// is only ever used by one thread at a time, and so is its heap. Larger blocks go to malloc.
#ifdef __cplusplus
extern "C" {
#endif
struct lua_heap;
struct lua_heap* lua_heap_open(void);
void lua_heap_close(struct lua_heap* heap);
// A lua_Alloc; `heap` is what lua_heap_open returned.
void* lua_heap_alloc(void* heap, void* block, size_t old_size, size_t new_size);
// Returns memory that no slab uses to the common heap; bytes returned. From any thread, never waits.
size_t lua_heap_trim(void);
#ifdef __cplusplus
}
#endif
