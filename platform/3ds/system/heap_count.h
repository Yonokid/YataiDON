#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

size_t yataidon_3ds_heap_in_use(void);
// Lets go of what can be had again (the sound files kept between screens); bytes freed. Never waits for a lock.
size_t yataidon_3ds_free_caches(void);

#ifdef __cplusplus
}
#endif
