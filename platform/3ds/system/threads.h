#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int yataidon_3ds_threads_created(void);
int yataidon_3ds_threads_failed(void);
// Tries `core`, then `other_core`. Core 0 is the main thread's, -2 the default one. Core 1 takes one thread, so only
// one helper may ask for it (threads.c says why). The helper must return soon after yataidon_3ds_closing() turns true.
bool yataidon_3ds_start_lasting_thread(void (*entry)(void*), size_t stack_size, int priority, int core, int other_core,
                                       int* used_core);
bool yataidon_3ds_closing(void);
// `wake` is called once yataidon_3ds_closing() is true, so that waiting threads can end.
void yataidon_3ds_at_closing(void (*wake)(void));
void yataidon_3ds_end_system_threads(void);
void yataidon_3ds_report_threads(void);
// Until it says otherwise, the calling worker goes before every other worker of its core. Nothing happens on other
// threads.
void yataidon_3ds_favour_this_worker(bool favoured);
void yataidon_3ds_background_worker(void);
void yataidon_3ds_new_threads_are_optional(bool optional);
void yataidon_3ds_this_is_the_main_thread(void);
// A line for every thread that waits and for every worker. addr2line on the build's elf names the addresses.
void yataidon_3ds_report_standstill(void (*emit)(const char* line));

// NULL if the size is not a worker's or no place is free; false if the block is not from the pool.
void* yataidon_3ds_take_stack(size_t alignment, size_t bytes);
bool yataidon_3ds_give_stack(void* block);

#ifdef __cplusplus
}
#endif
