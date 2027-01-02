#include "native-network.h"

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

extern void ps5_arc4random_buf(void* output, size_t size);
extern int sceNetInit(void);
extern int sceRandomGetRandomNumber(void* output, size_t size);

void yataidon_ps5_network_initialize(void) {
    signal(SIGPIPE, SIG_IGN); // a dropped connection must fail the write, not end the game
    sceNetInit();
}

static int random_bytes(void* output, size_t size) {
    unsigned char* bytes = output;
    while (size > 0) {
        const size_t chunk = size < 64 ? size : 64; // the most one call accepts
        if (sceRandomGetRandomNumber(bytes, chunk) < 0) {
            return -1;
        }
        bytes += chunk;
        size -= chunk;
    }
    return 0;
}

int mbedtls_hardware_poll(void* data, unsigned char* output, size_t size, size_t* written) {
    (void)data;
    *written = 0;
    if (random_bytes(output, size) != 0) {
        return -0x003C; // MBEDTLS_ERR_ENTROPY_SOURCE_FAILED
    }
    *written = size;
    return 0;
}

int64_t mbedtls_ms_time(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// package.py links arc4random (and so std::random_device) to these: the SDK's own is only seeded from the
// timestamp counter.
void yataidon_arc4random_buf(void* output, size_t size) {
    if (random_bytes(output, size) != 0) {
        ps5_arc4random_buf(output, size); // TLS does not come through here
    }
}

uint32_t yataidon_arc4random(void) {
    uint32_t value;
    yataidon_arc4random_buf(&value, sizeof(value));
    return value;
}
