// The socket service answers one call at a time, and a poll() that waits keeps its turn: every other call would stand
// still meanwhile. So nobody waits in there (linked with --wrap): look, sleep here, look again.
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

int __real_poll(struct pollfd* fds, nfds_t count, int timeout);

static int64_t now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

int __wrap_poll(struct pollfd* fds, nfds_t count, int timeout) {
    const int64_t began = now_us();
    for (;;) {
        const int ready = count > 0 ? __real_poll(fds, count, 0) : 0;
        if (ready != 0 || timeout == 0) {
            return ready;
        }
        const int64_t waited = now_us() - began;
        int64_t pause = waited < 50000 ? 1000 : waited < 500000 ? 4000 : 10000;
        if (timeout > 0) {
            const int64_t left = (int64_t)timeout * 1000 - waited;
            if (left <= 0) {
                return 0;
            }
            pause = pause < left ? pause : left;
        }
        nanosleep(&(struct timespec){.tv_nsec = (long)(pause * 1000)}, NULL);
    }
}
