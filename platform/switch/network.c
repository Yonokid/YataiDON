#include "network.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <switch.h>

void switch_network_initialize(void) {
    if (R_SUCCEEDED(romfsInit())) {
        atexit((void (*)(void))romfsExit);
    }
    // Each waiting call holds a session, so keep more of them than platform_download_connections().
    SocketInitConfig config = *socketGetDefaultInitConfig();
    config.num_bsd_sessions = 8;
    config.sb_efficiency = 8; // full-size buffers for 8 connections; the default covers 4
    if (R_SUCCEEDED(socketInitialize(&config))) {
        atexit(socketExit);
    }
}

int mbedtls_hardware_poll(void* data, unsigned char* output, size_t len, size_t* olen) {
    (void)data;
    randomGet(output, len);
    *olen = len;
    return 0;
}

int64_t mbedtls_ms_time(void) {
    return (int64_t)(armTicksToNs(armGetSystemTick()) / 1000000);
}

// devkitA64's std::random_device is a fixed-seed generator: signed requests would repeat their nonces.
unsigned int __wrap__ZNSt13random_device9_M_getvalEv(void* self) {
    (void)self;
    unsigned int value;
    randomGet(&value, sizeof(value));
    return value;
}
