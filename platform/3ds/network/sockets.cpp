#include "sockets.h"

#include <3ds.h>
#include <atomic>
#include <malloc.h>
#include <mutex>

namespace sockets {

    namespace {
        constexpr size_t BUFFER_SIZE = 0x100000;
        std::mutex mutex;
        int users = 0;
        u32* buffer = nullptr;
        std::atomic<int> matches = 0;
    } // namespace

    Match::Match() {
        matches++;
    }

    Match::~Match() {
        matches--;
    }

    bool in_match() {
        return matches > 0;
    }

    bool acquire() {
        std::scoped_lock lock(mutex);
        if (users == 0) {
            // soc:U wants a page-aligned buffer that stays alive until socExit.
            buffer = static_cast<u32*>(memalign(0x1000, BUFFER_SIZE));
            if (buffer == nullptr || R_FAILED(socInit(buffer, BUFFER_SIZE))) {
                free(buffer);
                buffer = nullptr;
                return false;
            }
        }
        users++;
        return true;
    }

    void release() {
        std::scoped_lock lock(mutex);
        if (--users == 0) {
            socExit();
            free(buffer);
            buffer = nullptr;
        }
    }

} // namespace sockets
