#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Mounts the bundled CA certificates and starts the socket driver. The game still runs offline without them.
void switch_network_initialize(void);

#ifdef __cplusplus
}
#endif
