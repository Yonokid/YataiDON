#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Makes SQLite's Unix file layer usable on a device path such as "data:/scores.db". Returns SQLITE_OK (0).
int yataidon_3ds_sqlite_initialize(void);

#ifdef __cplusplus
}
#endif
