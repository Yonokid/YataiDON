#pragma once

// The console's socket service can be started only once: all that is online shares it.
namespace sockets {

    // False if the service cannot be had. Each true needs a release() once the caller has closed its sockets.
    bool acquire();
    void release();

    struct Match {
        Match();
        ~Match();
        Match(const Match&) = delete;
        Match& operator=(const Match&) = delete;
    };
    bool in_match();

} // namespace sockets
