// This toolchain's std::random_device gives the same numbers on every start; the linker sends its reads here (--wrap).
// Nothing here has to be secret.

#include <3ds.h>
#include <atomic>
#include <random>

extern "C" std::random_device::result_type __wrap__ZNSt13random_device9_M_getvalEv(std::random_device*) {
    // splitmix64
    static std::atomic<u32> calls{0};
    u64 mixed = svcGetSystemTick() + (osGetTime() << 20) + (calls.fetch_add(1) + 1) * 0x9E3779B97F4A7C15ull;
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ull;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBull;
    const u32 seed = static_cast<u32>((mixed ^ (mixed >> 31)) >> 32);
    return seed;
}
