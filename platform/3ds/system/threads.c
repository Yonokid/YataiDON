// Every std::thread, std::jthread and std::async ends up here (--wrap=__syscall_thread_create). libctru's own version
// gives a 32 KB stack at the lowest priority on the main thread's core.
#include "threads.h"

#include <3ds.h>
#include <errno.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

struct __pthread_t;

#define WORKER_STACK (256 * 1024)
// Just below the main thread (0x30), so a worker sharing its core never delays a frame.
#define WORKER_PRIORITY 0x31

// The kernel never switches between threads of equal priority on these cores: one runs until it blocks. A worker
// that computes for seconds (resampling a song takes about 15 s) would hold up every other worker on its core,
// and with them the main thread whenever it waits for one of those (the picture loaders: a song then starts 15 s
// late). So a thread starts one step above the rest and keeps that for YOUNG_NS, which lets a short job run at
// once. After that it sits at RESTING_PRIORITY, where a supervisor (on core 3) hands a turn (the higher
// step again) to one resting worker after another, TURN_NS each: a worker with the turn takes its core from a
// resting one and keeps it until it blocks or the turn moves on. Sleeping workers get turns too, so two busy
// ones on a core share it unevenly; this is a guard against starving, not a fair scheduler.
//
// No lock is involved, so no thread ever waits for one that is not running. A worker publishes a handle to
// itself and takes it back before it ends; the supervisor and the helpers below use handles only while they are counted
// in handle_users, and a worker closes its handle only once it has seen that at zero after taking the handle back.
#define MAX_WORKERS 128
#define RESTING_PRIORITY (WORKER_PRIORITY + 1)
#define BACKGROUND_PRIORITY (RESTING_PRIORITY + 1)
#define HELPED_PRIORITY 0x1B
// A worker doing what the player waits for (yataidon_3ds_favour_this_worker): above every other worker of its core for
// as long as it asks. Level with the main thread, so only on the cores that one does not use.
#define FAVOURED_PRIORITY (WORKER_PRIORITY - 1)
#define YOUNG_NS 250000000ULL
#define TURN_NS 10000000LL

#define MAX_HELD 8
#define MAX_WAITERS 16

struct worker {
    void* (*func)(void*);
    void* arg;
    atomic_bool used;
    _Atomic(Handle) handle;        // the worker's own handle to itself, 0 while the supervisor must leave it alone
    u64 born;                      // system tick; written before handle, as is young
    bool young;                    // the supervisor's from then on
    _Atomic(void*) held[MAX_HELD]; // the locks this worker holds or waits for; written by itself only
    _Atomic(void*) waiting_for;    // the one it waits for
    atomic_bool raised;            // above its own priority, for someone who waits for a lock it holds
    atomic_bool apart;             // on a core the main thread does not use; written before the thread starts
    atomic_bool favoured;          // written by the worker itself
    atomic_bool background;        // likewise
};

static struct worker workers[MAX_WORKERS];
static atomic_int slots; // the first so many have ever been used; the lowest free one is taken first
static atomic_bool supervisor_started;
static atomic_int handle_users;
static atomic_int waiters;                 // threads that wait for one of these
static _Atomic(void*) waited[MAX_WAITERS]; // the locks the game, the mixer and the feeders wait for right now
static _Thread_local struct worker* this_worker;
static _Thread_local bool optional_threads;
static atomic_uint next_worker;
static atomic_int created;
static atomic_int failed;
static atomic_uint refused; // priority changes or self-handles, by the kernel

static bool usage(ResourceLimitType type, s64* now, s64* most) {
    Handle limit;
    if (R_FAILED(svcGetResourceLimit(&limit, CUR_PROCESS_HANDLE))) {
        return false;
    }
    const bool ok = R_SUCCEEDED(svcGetResourceLimitCurrentValues(now, limit, &type, 1)) &&
                    R_SUCCEEDED(svcGetResourceLimitLimitValues(most, limit, &type, 1));
    svcCloseHandle(limit);
    return ok;
}

// An app's 32 threads are counted for the whole console. So every thread that lives as long as the game is started
// here, or wakes through yataidon_3ds_at_closing, ends before the program closes and is let go. What is still there
// then is named in the log.
#define SYSTEM_THREADS 10
#define CLOSING_CALLS 8
static Thread system_threads[SYSTEM_THREADS];
static ThreadFunc system_entries[SYSTEM_THREADS];
static void (*_Atomic closing_calls[CLOSING_CALLS])(void);
static atomic_int closing_call_count;
static atomic_int system_thread_count;
static atomic_bool closing;

// Starts the kernel refused. Core 1, the system core, takes one thread of ours. A start refused there stays counted as
// a thread until the console is switched off: the kernel counts it before it checks the core, and gives it back only
// for a thread that already has an owner. When the watchdog and the supervisor asked for that core although the
// log's writer had it, every launch started with two more threads than the one before. So nobody may ask for a core
// that it will not get.
static atomic_int starts_refused;

static Thread start_on(void (*entry)(void*), void* arg, size_t stack_size, int priority, int core) {
    const Thread thread = threadCreate(entry, arg, stack_size, priority, core, false);
    if (!thread) {
        atomic_fetch_add(&starts_refused, 1);
    }
    return thread;
}

bool yataidon_3ds_start_lasting_thread(void (*entry)(void*), size_t stack_size, int priority, int core, int other_core,
                                       int* used_core) {
    const int slot = atomic_fetch_add(&system_thread_count, 1);
    if (slot >= SYSTEM_THREADS) {
        printf("threads: no place for another helper, %d is the most\n", SYSTEM_THREADS);
        return false;
    }
    system_entries[slot] = entry;
    system_threads[slot] = start_on(entry, NULL, stack_size, priority, core);
    if (!system_threads[slot] && other_core != core) {
        core = other_core;
        system_threads[slot] = start_on(entry, NULL, stack_size, priority, core);
    }
    if (system_threads[slot] && used_core) {
        *used_core = core;
    }
    return system_threads[slot] != NULL;
}

void yataidon_3ds_at_closing(void (*wake)(void)) {
    const int slot = atomic_fetch_add(&closing_call_count, 1);
    if (slot < CLOSING_CALLS) {
        atomic_store(&closing_calls[slot], wake);
    } else { // the thread behind it sleeps on, and closing waits 1.5 s for it
        printf("threads: no place for another closing call, %d is the most\n", CLOSING_CALLS);
    }
}

bool yataidon_3ds_closing(void) {
    return atomic_load(&closing);
}

void yataidon_3ds_end_system_threads(void) {
    if (atomic_exchange(&closing, true)) {
        return;
    }
    for (int i = 0; i < CLOSING_CALLS; i++) {
        void (*const wake)(void) = atomic_load(&closing_calls[i]);
        if (wake) {
            wake();
        }
    }
    int started = 0, ended = 0;
    bool has_ended[SYSTEM_THREADS] = {false};
    for (int i = 0; i < SYSTEM_THREADS; i++) {
        // Not for ever: a program that is closing because it broke must still close. (Running out of time is a result
        // above zero, no failure to R_FAILED.)
        if (system_threads[i] && system_threads[i] != threadGetCurrent()) {
            started++;
            has_ended[i] = threadJoin(system_threads[i], 1500000000ULL) == 0;
            ended += has_ended[i] ? 1 : 0;
        }
    }
    int left = MAX_WORKERS;
    for (int wait = 0; wait < 10 && left > 0; wait++) {
        left = 0;
        for (int i = 0; i < MAX_WORKERS; i++) {
            left += atomic_load(&workers[i].used) ? 1 : 0;
        }
        if (left > 0) {
            svcSleepThread(10000000);
        }
    }
    for (int i = 0; i < MAX_WORKERS && left > 0; i++) {
        if (atomic_load(&workers[i].used)) {
            // A std::thread's argument is its state, whose vtable says what it runs (addr2line on the build's elf).
            void* const* state = workers[i].arg;
            printf("threads: a worker is still there (two end later), %p state %p\n", (void*)(uintptr_t)workers[i].func,
                   state ? *state : NULL);
        }
    }
    // With the helpers the supervisor is gone; a thread that waits for a lock may still be using them, though not for
    // ever.
    Handle handles[MAX_WORKERS] = {0};
    for (int i = 0; ended == started && i < MAX_WORKERS; i++) {
        handles[i] = atomic_exchange(&workers[i].handle, 0);
    }
    for (int i = 0; i < 100 && atomic_load(&handle_users) > 0; i++) {
        svcSleepThread(1000000);
    }
    for (int i = 0; atomic_load(&handle_users) == 0 && i < MAX_WORKERS; i++) {
        if (handles[i]) {
            svcCloseHandle(handles[i]);
        }
    }
    s64 now = -1, most = -1;
    usage(RESLIMIT_THREAD, &now, &most);
    printf("threads: %d of %d helpers ended, %d workers left, %d alive of %d\n", ended, started, left, (int)now,
           (int)most);
    // The console counts a thread until its last handle is closed, not only until it ends. So
    // they are let go here and not left to the end of the process; one that stays counted all the same is named.
    int freed = 0;
    for (int i = 0; i < SYSTEM_THREADS; i++) {
        if (!has_ended[i]) {
            continue;
        }
        const Thread thread = system_threads[i];
        const s64 before = now;
        system_threads[i] = NULL;
        threadFree(thread);
        usage(RESLIMIT_THREAD, &now, &most);
        freed++;
        if (now >= before) {
            printf("threads: helper %d (%p) is still counted\n", i, (void*)(uintptr_t)system_entries[i]);
        }
    }
    printf("threads: %d helpers let go, %d alive of %d, %d starts were refused\n", freed, (int)now, (int)most,
           atomic_load(&starts_refused));
}

void yataidon_3ds_report_threads(void) {
    s64 now = -1, most = -1;
    usage(RESLIMIT_THREAD, &now, &most);
    printf("threads: %d alive of %d at the start\n", (int)now, (int)most);
}

static void report_refusal(size_t stack_size) {
    static atomic_int lines;
    if (atomic_fetch_add(&lines, 1) >= 10) {
        return;
    }
    s64 threads = -1, threads_most = -1, memory = -1, memory_most = -1;
    usage(RESLIMIT_THREAD, &threads, &threads_most);
    usage(RESLIMIT_COMMIT, &memory, &memory_most);
    void* block = memalign(8, stack_size);
    printf("threads: a start was refused: %d alive of %d, %d of %d kB committed, a %u kB stack %s\n", (int)threads,
           (int)threads_most, (int)(memory / 1024), (int)(memory_most / 1024), (unsigned)(stack_size / 1024),
           block ? "fits the heap" : "does not fit the heap");
    free(block);
}

static void set_priority(Handle handle, s32 priority) {
    if (R_FAILED(svcSetThreadPriority(handle, priority))) {
        atomic_fetch_add(&refused, 1);
    }
}

// --- Waiting for a lock ---
// The locks here know nothing of priorities. A worker that lost its core while it held one (the heap's, the sound
// streams') kept the game or the mixer waiting until its turn came round again: 120 ms in a test with six busy
// workers. So whoever has to wait raises the worker that holds this very lock, and the one that worker may be waiting
// for, until it lets go. Only those: raising every worker with some lock let one that computes for long keep the poses'
// threads from running. Everything below is called by threads counted in handle_users.

static bool holds(struct worker* worker, const void* lock) {
    for (int i = 0; i < MAX_HELD; i++) {
        if (atomic_load(&worker->held[i]) == lock) {
            return true;
        }
    }
    return false;
}

static bool wanted(const void* lock) {
    for (int i = 0; i < MAX_WAITERS; i++) {
        if (atomic_load(&waited[i]) == lock) {
            return true;
        }
    }
    for (int i = 0; i < atomic_load(&slots); i++) {
        if (atomic_load(&workers[i].raised) && atomic_load(&workers[i].waiting_for) == lock) {
            return true;
        }
    }
    return false;
}

static s32 resting_priority(struct worker* worker) {
    return atomic_load(&worker->background) ? BACKGROUND_PRIORITY : RESTING_PRIORITY;
}

static void raise_worker(struct worker* worker) {
    const Handle handle = atomic_load(&worker->handle);
    if (handle && !atomic_exchange(&worker->raised, true)) {
        set_priority(handle, HELPED_PRIORITY);
    }
}

static void raise_holders(const void* lock, int depth) {
    for (int i = 0; i < atomic_load(&slots); i++) {
        struct worker* worker = &workers[i];
        if (worker != this_worker && atomic_load(&worker->used) && holds(worker, lock)) {
            raise_worker(worker);
            const void* next = atomic_load(&worker->waiting_for);
            if (next && next != lock && depth < 4) {
                raise_holders(next, depth + 1);
            }
        }
    }
}

static void settle_priority(struct worker* worker, Handle handle, s32 priority) {
    if (!atomic_load(&worker->raised)) {
        bool favoured;
        do { // the worker may change its mind meanwhile
            favoured = atomic_load(&worker->favoured);
            set_priority(handle, favoured ? FAVOURED_PRIORITY : priority);
        } while (atomic_load(&worker->favoured) != favoured);
        if (atomic_load(&worker->raised)) {
            set_priority(handle, HELPED_PRIORITY);
        }
    }
}

static bool holds_wanted(struct worker* worker) {
    for (int i = 0; i < MAX_HELD; i++) {
        const void* lock = atomic_load(&worker->held[i]);
        if (lock && wanted(lock)) {
            return true;
        }
    }
    return false;
}

static void lower_if_done(struct worker* worker) {
    if (!atomic_load(&worker->raised) || holds_wanted(worker)) {
        return;
    }
    const Handle handle = atomic_load(&worker->handle);
    if (atomic_exchange(&worker->raised, false) && handle) {
        settle_priority(worker, handle, worker->young ? WORKER_PRIORITY : resting_priority(worker));
    }
    // Whoever came to wait after the look above found the worker still raised and left it at that. A thread says what
    // it waits for before it looks at `raised`: either it saw that cleared, or its lock is seen here.
    if (holds_wanted(worker)) {
        raise_worker(worker);
    }
}

void yataidon_3ds_favour_this_worker(bool favoured) {
    struct worker* const worker = this_worker;
    if (!worker || !atomic_load(&worker->apart)) {
        return;
    }
    atomic_fetch_add(&handle_users, 1);
    const Handle handle = atomic_load(&worker->handle);
    if (handle) {
        atomic_store(&worker->favoured, favoured);
        settle_priority(worker, handle, worker->young ? WORKER_PRIORITY : resting_priority(worker));
    }
    atomic_fetch_sub(&handle_users, 1);
}

void yataidon_3ds_background_worker(void) {
    if (this_worker) { // seen when it next goes to rest
        atomic_store(&this_worker->background, true);
    }
}

static void worker_main(void* slot) {
    struct worker* worker = slot;
    this_worker = worker;
    Handle self = 0;
    if (R_SUCCEEDED(svcDuplicateHandle(&self, CUR_THREAD_HANDLE))) {
        worker->born = svcGetSystemTick();
        worker->young = true;
        atomic_store(&worker->handle, self);
    } else {
        atomic_fetch_add(&refused, 1);
    }
    worker->func(worker->arg);
    if (self && atomic_exchange(&worker->handle, 0)) { // else the program is closing and has closed it
        while (atomic_load(&handle_users) > 0) {
            svcSleepThread(50000);
        }
        svcCloseHandle(self);
    }
    // The thread still frees memory on its way out, when the slot may be another's already.
    this_worker = NULL;
    atomic_store(&worker->used, false);
}

// libctru's own version unmaps both heaps and only then ends the process. Threads that are still running
// at that moment (the supervisor below, the sound threads) have their stacks in that heap: that ended
// in a data abort in supervisor_main when the game was closed from the Home Menu. The kernel frees the
// memory with the process; nothing has to be unmapped by hand.
// The rest of libctru's version stays: aptExit leaves its last word to the Home Menu (APT_CloseApplication)
// in __system_retAddr for this moment. Without it the Home Menu never learned that the game had
// closed, froze, and the system restarted with an error.
extern void (*__system_retAddr)(void);

void __attribute__((noreturn)) __libctru_exit(int rc) {
    (void)rc;
    yataidon_3ds_end_system_threads();
    if (__system_retAddr) {
        __system_retAddr();
    }
    svcExitProcess();
    for (;;) {
    }
}

static void supervisor_main(void* unused) {
    (void)unused;
    int turn = -1; // slot that holds the turn
    while (!yataidon_3ds_closing()) {
        svcSleepThread(TURN_NS);
        atomic_fetch_add(&handle_users, 1);
        const int used = atomic_load(&slots); // only ever grows, so `turn` is below it
        for (int i = 0; i < used; i++) {
            lower_if_done(&workers[i]); // raised just as the thread that waited was served
        }
        const u64 now = svcGetSystemTick();
        if (turn >= 0) {
            // The slot may belong to a new thread by now, which keeps its first priority.
            const Handle handle = atomic_load(&workers[turn].handle);
            if (handle && !workers[turn].young) {
                settle_priority(&workers[turn], handle, resting_priority(&workers[turn]));
            }
        }
        int resting = 0;
        int next_turn = -1;
        Handle next_handle = 0;
        for (int step = 1; step <= used; step++) {
            const int i = (turn + step) % used;
            struct worker* worker = &workers[i];
            const Handle handle = atomic_load(&worker->handle);
            if (!handle) {
                continue;
            }
            if (worker->young) {
                if ((now - worker->born) * 1000000000ULL / SYSCLOCK_ARM11 < YOUNG_NS) {
                    continue;
                }
                worker->young = false;
                settle_priority(worker, handle, resting_priority(worker));
            }
            if (atomic_load(&worker->favoured)) {
                continue;
            }
            resting++;
            if (next_turn < 0 && i != turn) {
                next_turn = i;
                next_handle = handle;
            }
        }
        // A lone resting worker has nobody to take turns with, and must not stand level with the young ones.
        if (resting >= 2 && next_turn >= 0) {
            settle_priority(&workers[next_turn], next_handle, WORKER_PRIORITY);
            turn = next_turn;
        } else {
            turn = -1;
        }
        atomic_fetch_sub(&handle_users, 1);
    }
}

static void* main_thread;

void yataidon_3ds_this_is_the_main_thread(void) {
    main_thread = getThreadLocalStorage();
}

// A thread enters itself before it waits and leaves when it goes on. Read by yataidon_3ds_report_standstill.
#define MAX_STANDING 48
struct standing {
    atomic_bool used;
    atomic_bool filled;
    const char* kind;
    const void* what;
    const void* caller;
    const u32* stack;
    struct worker* worker; // NULL: the main thread, or a helper of the platform's
    bool main;
    u64 since;
};
static struct standing standing[MAX_STANDING];

static int stand(const char* kind, const void* what, const void* caller, u64 since, const void* stack) {
    for (int i = 0; i < MAX_STANDING; i++) {
        if (!atomic_load_explicit(&standing[i].used, memory_order_relaxed) &&
            !atomic_exchange(&standing[i].used, true)) {
            struct standing* const place = &standing[i];
            place->kind = kind;
            place->what = what;
            place->caller = caller;
            place->stack = stack;
            place->worker = this_worker;
            place->main = getThreadLocalStorage() == main_thread;
            place->since = since;
            atomic_store(&place->filled, true);
            return i;
        }
    }
    return -1;
}

static void go_on(int place) {
    if (place >= 0) {
        atomic_store(&standing[place].filled, false);
        atomic_store(&standing[place].used, false);
    }
}

extern void _fini(void); // the last of the code

// Words on the stack that follow a call in the code.
static int calls_on_stack(const u32* stack, char* out, size_t room) {
    MemInfo memory;
    PageInfo page;
    if (R_FAILED(svcQueryMemory(&memory, &page, (u32)stack)) || !(memory.perm & MEMPERM_READ)) {
        return 0;
    }
    const u32* end = (const u32*)(memory.base_addr + memory.size);
    if (end > stack + 2048) {
        end = stack + 2048;
    }
    int used = 0;
    for (int found = 0; stack < end && found < 24 && room - (size_t)used > 12; stack++) {
        const u32 address = *stack;
        if (address % 4 != 0 || address < 0x00100004 || address >= (u32)_fini) {
            continue;
        }
        const u32 before = *(const u32*)(address - 4);
        const bool call = (before & 0x0F000000) == 0x0B000000 || (before & 0x0FFFFFF0) == 0x012FFF30;
        if (call) {
            used += snprintf(out + used, room - (size_t)used, " %lx", (unsigned long)address);
            found++;
        }
    }
    return used;
}

void yataidon_3ds_report_standstill(void (*emit)(const char* line)) {
    static char line[400]; // one caller, the watchdog, with a small stack
    int alive = 0;
    for (int i = 0; i < MAX_WORKERS; i++) {
        alive += atomic_load(&workers[i].used) ? 1 : 0;
    }
    snprintf(line, sizeof(line), "standstill: %d workers alive, %d created, %d waiters, %d handle users, %d refused",
             alive, atomic_load(&created), atomic_load(&waiters), atomic_load(&handle_users),
             (int)atomic_load(&refused));
    emit(line);
    const u64 now = svcGetSystemTick();
    for (int i = 0; i < MAX_STANDING; i++) {
        const struct standing place = {.kind = standing[i].kind,
                                       .what = standing[i].what,
                                       .caller = standing[i].caller,
                                       .stack = standing[i].stack,
                                       .worker = standing[i].worker,
                                       .main = standing[i].main,
                                       .since = standing[i].since};
        if (!atomic_load(&standing[i].filled)) {
            continue;
        }
        char who[24] = "helper";
        if (place.main) {
            snprintf(who, sizeof(who), "main thread");
        } else if (place.worker) {
            snprintf(who, sizeof(who), "worker %d", (int)(place.worker - workers));
        }
        const int used =
            snprintf(line, sizeof(line), "standstill: %s, %s %p from %p for %lu ms, stack:", who, place.kind,
                     place.what, place.caller, (unsigned long)((now - place.since) / (SYSCLOCK_ARM11 / 1000)));
        calls_on_stack(place.stack, line + used, sizeof(line) - (size_t)used);
        emit(line);
    }
    for (int i = 0; i < MAX_WORKERS; i++) {
        const struct worker* const worker = &workers[i];
        if (!atomic_load(&worker->used)) {
            continue;
        }
        void* const* const state = worker->arg;
        int used = snprintf(line, sizeof(line), "standstill: worker %d runs %p, handle %s, %s, waits for %p, holds", i,
                            state ? *state : NULL, atomic_load(&worker->handle) ? "yes" : "no",
                            atomic_load(&worker->raised) ? "raised" : "not raised", atomic_load(&worker->waiting_for));
        for (int j = 0; j < MAX_HELD; j++) {
            void* const lock = atomic_load(&worker->held[j]);
            if (lock) {
                used += snprintf(line + used, sizeof(line) - (size_t)used, " %p", lock);
            }
        }
        emit(line);
    }
}

void __real_LightLock_Lock(LightLock* lock);
int __real_LightLock_TryLock(LightLock* lock);
void __real_LightLock_Unlock(LightLock* lock);
void __real_RecursiveLock_Lock(RecursiveLock* lock);
int __real_RecursiveLock_TryLock(RecursiveLock* lock);
void __real_RecursiveLock_Unlock(RecursiveLock* lock);
void __real_LightEvent_Wait(LightEvent* event);
Result __real_threadJoin(Thread thread, u64 timeout_ns);
Result __real_svcSendSyncRequest(Handle session);

static void wait_for(LightLock* light, RecursiveLock* recursive, const void* caller) {
    void* const lock = light ? (void*)light : (void*)recursive;
    const u64 since = svcGetSystemTick();
    int slot = -1;
    atomic_fetch_add(&handle_users, 1);
    if (this_worker) {
        atomic_store(&this_worker->waiting_for, lock);
        if (atomic_load(&this_worker->raised)) {
            raise_holders(lock, 0);
        }
    } else {
        atomic_fetch_add(&waiters, 1);
        for (int i = 0; i < MAX_WAITERS && slot < 0; i++) {
            void* nothing = NULL;
            slot = atomic_compare_exchange_strong(&waited[i], &nothing, lock) ? i : -1;
        }
        raise_holders(lock, 0);
    }
    atomic_fetch_sub(&handle_users, 1); // may wait for long, and must not keep workers from ending
    const int place = stand("lock", lock, caller, since, __builtin_frame_address(0));
    if (light) {
        __real_LightLock_Lock(light);
    } else {
        __real_RecursiveLock_Lock(recursive);
    }
    go_on(place);
    if (this_worker) {
        atomic_store(&this_worker->waiting_for, NULL);
    } else {
        if (slot >= 0) {
            atomic_store(&waited[slot], NULL);
        }
        atomic_fetch_sub(&waiters, 1);
        atomic_fetch_add(&handle_users, 1);
        for (int i = 0; i < atomic_load(&slots); i++) {
            lower_if_done(&workers[i]);
        }
        atomic_fetch_sub(&handle_users, 1);
    }
}

// Noted before it is held, so that whoever finds it taken also finds who has it.
static void note_lock(void* lock) {
    for (int i = 0; this_worker && i < MAX_HELD; i++) {
        if (atomic_load_explicit(&this_worker->held[i], memory_order_relaxed) == NULL) {
            atomic_store(&this_worker->held[i], lock);
            return;
        }
    }
}

static void lock_taken(void* lock) {
    if (this_worker && atomic_load(&waiters) > 0 && wanted(lock)) { // snatched from under somebody who waits
        atomic_fetch_add(&handle_users, 1);
        raise_worker(this_worker);
        atomic_fetch_sub(&handle_users, 1);
    }
}

static void forget_lock(void* lock) {
    for (int i = MAX_HELD - 1; this_worker && i >= 0; i--) {
        if (atomic_load_explicit(&this_worker->held[i], memory_order_relaxed) == lock) {
            atomic_store(&this_worker->held[i], NULL);
            break;
        }
    }
    if (this_worker && atomic_load(&this_worker->raised)) {
        atomic_fetch_add(&handle_users, 1);
        lower_if_done(this_worker);
        atomic_fetch_sub(&handle_users, 1);
    }
}

void __wrap_LightLock_Lock(LightLock* lock) {
    note_lock(lock);
    if (__real_LightLock_TryLock(lock) != 0) {
        wait_for(lock, NULL, __builtin_return_address(0));
    }
    lock_taken(lock);
}

int __wrap_LightLock_TryLock(LightLock* lock) {
    note_lock(lock);
    const int failed = __real_LightLock_TryLock(lock);
    if (failed) {
        forget_lock(lock);
    }
    return failed;
}

void __wrap_LightLock_Unlock(LightLock* lock) {
    __real_LightLock_Unlock(lock);
    forget_lock(lock);
}

void __wrap_RecursiveLock_Lock(RecursiveLock* lock) {
    note_lock(lock);
    if (__real_RecursiveLock_TryLock(lock) != 0) {
        wait_for(NULL, lock, __builtin_return_address(0));
    }
    lock_taken(lock);
}

int __wrap_RecursiveLock_TryLock(RecursiveLock* lock) {
    note_lock(lock);
    const int failed = __real_RecursiveLock_TryLock(lock);
    if (failed) {
        forget_lock(lock);
    }
    return failed;
}

void __wrap_RecursiveLock_Unlock(RecursiveLock* lock) {
    __real_RecursiveLock_Unlock(lock);
    forget_lock(lock);
}

// Condition variables, in place of libctru's, whose word counts the waiters below zero. A thread that waits there
// counts itself, lets go of the lock and only then asks the kernel to sleep while the count is below zero. In between a
// wake-up is lost as soon as somebody else counts himself as well: with two waiters and one wake-up (-2 to -1), and
// also after waking all, when the count goes to 0 and the next one to wait takes it to -1 again before the first is
// asleep. The second needs waiters with different conditions on one variable, as ImagePrefetch in texture.cpp has.
// Here the word counts the wake-ups. A waiter notes it while it still holds the lock and sleeps only while it is
// unchanged, so whatever happens after that ends its sleep. Everybody is woken every time; every wait has to look
// again at what it waits for anyway. All three functions belong together: libctru's own ones read the word differently.
static bool sleep_on(CondVar* cv, LightLock* lock, s64 timeout_ns, const void* caller, const void* stack) {
    const u64 since = svcGetSystemTick();
    const int place = stand("condition", cv, caller, since, stack);
    const s32 unchanged_below = (s32)((u32)__atomic_load_n(cv, __ATOMIC_RELAXED) + 1);
    LightLock_Unlock(lock);
    bool timed_out = false;
    if (timeout_ns < 0) {
        syncArbitrateAddress(cv, ARBITRATION_WAIT_IF_LESS_THAN, unchanged_below);
    } else {
        const Result result =
            syncArbitrateAddressWithTimeout(cv, ARBITRATION_WAIT_IF_LESS_THAN_TIMEOUT, unchanged_below, timeout_ns);
        timed_out = R_DESCRIPTION(result) == RD_TIMEOUT;
    }
    LightLock_Lock(lock);
    go_on(place);
    return timed_out;
}

void __wrap_CondVar_Wait(CondVar* cv, LightLock* lock) {
    sleep_on(cv, lock, -1, __builtin_return_address(0), __builtin_frame_address(0));
}

int __wrap_CondVar_WaitTimeout(CondVar* cv, LightLock* lock, s64 timeout_ns) {
    return sleep_on(cv, lock, timeout_ns, __builtin_return_address(0), __builtin_frame_address(0));
}

void __wrap_CondVar_WakeUp(CondVar* cv, s32 num_threads) {
    (void)num_threads;
    __atomic_fetch_add(cv, 1, __ATOMIC_SEQ_CST);
    syncArbitrateAddress(cv, ARBITRATION_SIGNAL, ARBITRATION_SIGNAL_ALL);
}

void __wrap_LightEvent_Wait(LightEvent* event) {
    const u64 since = svcGetSystemTick();
    const int place = stand("event", event, __builtin_return_address(0), since, __builtin_frame_address(0));
    __real_LightEvent_Wait(event);
    go_on(place);
}

Result __wrap_threadJoin(Thread thread, u64 timeout_ns) {
    const u64 since = svcGetSystemTick();
    const int place = stand("end of thread", thread, __builtin_return_address(0), since, __builtin_frame_address(0));
    const Result result = __real_threadJoin(thread, timeout_ns);
    go_on(place);
    return result;
}

Result __wrap_svcSendSyncRequest(Handle session) {
    const u64 since = svcGetSystemTick();
    const u32 command = getThreadCommandBuffer()[0];
    const int place =
        stand("service", (const void*)command, __builtin_return_address(0), since, __builtin_frame_address(0));
    const Result result = __real_svcSendSyncRequest(session);
    go_on(place);
    return result;
}

// ---- Workers' stacks ----
// libctru takes a thread's block (its own words, the stack, the thread-local variables) from the heap and returns it
// when the thread is freed. Loaders come and go all the time, and 256 kB in one piece was the first thing a heap in
// pieces could not give. So the usual number of workers has places of its own, taken once.
#define STACK_PLACES 12
#define STACK_PLACE (WORKER_STACK + 8 * 1024)
#define STACK_ALIGN 64
#define OWN_STACK_REST_MS 500
static _Atomic(char*) stack_pool;
static atomic_bool stack_used[STACK_PLACES];
static u64 stack_free_at[STACK_PLACES]; // written before stack_used is cleared, read after it is set

static void make_stack_pool(void) {
    static atomic_flag made = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set(&made)) {
        atomic_store(&stack_pool, memalign(STACK_ALIGN, STACK_PLACES * STACK_PLACE));
    }
}

void* yataidon_3ds_take_stack(size_t alignment, size_t bytes) {
    char* const pool = atomic_load(&stack_pool);
    if (!pool || alignment > STACK_ALIGN || bytes < WORKER_STACK || bytes > STACK_PLACE) {
        return NULL;
    }
    for (int i = 0; i < STACK_PLACES; i++) {
        bool expected = false;
        if (atomic_compare_exchange_strong(&stack_used[i], &expected, true)) {
            if (svcGetSystemTick() >= stack_free_at[i]) {
                return pool + i * STACK_PLACE;
            }
            atomic_store(&stack_used[i], false);
        }
    }
    return NULL;
}

bool yataidon_3ds_give_stack(void* block) {
    char* const pool = atomic_load_explicit(&stack_pool, memory_order_relaxed);
    const size_t offset = (uintptr_t)block - (uintptr_t)pool;
    if (!pool || offset >= STACK_PLACES * STACK_PLACE) {
        return false;
    }
    // A detached thread returns its own stack and still runs on it for a moment.
    const bool own = (uintptr_t)__builtin_frame_address(0) - (uintptr_t)block < STACK_PLACE;
    stack_free_at[offset / STACK_PLACE] = own ? svcGetSystemTick() + OWN_STACK_REST_MS * (SYSCLOCK_ARM11 / 1000) : 0;
    atomic_store(&stack_used[offset / STACK_PLACE], false);
    return true;
}

static struct worker* reserve_worker(void* (*func)(void*), void* arg) {
    for (int i = 0; i < MAX_WORKERS; i++) {
        bool expected = false;
        if (atomic_compare_exchange_strong(&workers[i].used, &expected, true)) {
            workers[i].func = func;
            workers[i].arg = arg;
            for (int j = 0; j < MAX_HELD; j++) {
                atomic_store(&workers[i].held[j], NULL);
            }
            atomic_store(&workers[i].waiting_for, NULL);
            atomic_store(&workers[i].raised, false);
            atomic_store(&workers[i].favoured, false);
            atomic_store(&workers[i].background, false);
            int most = atomic_load(&slots);
            while (most <= i && !atomic_compare_exchange_weak(&slots, &most, i + 1)) {
            }
            return &workers[i];
        }
    }
    return NULL;
}

void yataidon_3ds_new_threads_are_optional(bool optional) {
    optional_threads = optional;
}

int __wrap___syscall_thread_create(struct __pthread_t** thread, void* (*func)(void*), void* arg, void* stack_addr,
                                   size_t stack_size) {
    if (stack_addr) {
        return EINVAL;
    }
    if (stack_size < WORKER_STACK) {
        stack_size = WORKER_STACK;
    }
    if (!atomic_exchange(&supervisor_started, true)) {
        // Above every thread it steers. Not on the main thread's core, which a pass would interrupt every TURN_NS, nor
        // on the mixer's (2).
        yataidon_3ds_start_lasting_thread(supervisor_main, 8 * 1024, 0x19, 3, 0, NULL);
    }
    make_stack_pool();
    struct worker* worker = reserve_worker(func, arg);
    const ThreadFunc entry = worker ? worker_main : (ThreadFunc)func;
    void* const entry_arg = worker ? (void*)worker : arg;
    const int core = 2 + (int)(atomic_fetch_add(&next_worker, 1) & 1);
    Thread created_thread = NULL;
    // A place may come free, and without one the caller gets an exception, which for most ends the program. Not for the
    // loaders: an ended thread keeps its place until it is joined, often by the one who asks here.
    const int attempts = optional_threads ? 3 : 300;
    for (int attempt = 0; !created_thread && attempt < attempts; attempt++) {
        if (attempt == 1 && !optional_threads) {
            report_refusal(stack_size);
        }
        if (attempt > 0) {
            svcSleepThread(10 * 1000 * 1000);
        }
        if (worker) {
            atomic_store(&worker->apart, true);
        }
        created_thread = start_on(entry, entry_arg, stack_size, WORKER_PRIORITY, core);
        if (!created_thread) {
            if (worker) {
                atomic_store(&worker->apart, false);
            }
            // The kernel refuses a core the process may not use; the default core always works.
            created_thread = start_on(entry, entry_arg, stack_size, WORKER_PRIORITY, -2);
        }
    }
    if (!created_thread) {
        if (worker) {
            atomic_store(&worker->used, false);
        }
        atomic_fetch_add(&failed, 1);
        return ENOMEM;
    }
    atomic_fetch_add(&created, 1);
    *thread = (struct __pthread_t*)created_thread;
    return 0;
}

int yataidon_3ds_threads_created(void) {
    return atomic_load(&created);
}

int yataidon_3ds_threads_failed(void) {
    return atomic_load(&failed);
}
