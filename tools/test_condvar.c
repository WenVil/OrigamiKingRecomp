// Exercise the real Horizon condition-variable implementation. In particular,
// the SDK reacquires its mutex after timeout, but not after a successful signal.
#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/kernel.c"
#undef NDEBUG
#include <assert.h>

// Unused platform/IPC entry points from the included kernel translation unit.
// Abort if a test accidentally leaves the synchronization code under test.
Module g_modules[4];
int g_nmodules;
uint32_t vi_vsync_handle(void) { abort(); }
void rt_fatal_trace(void) { abort(); }
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void plat_thread_guest(int prio) { (void)prio; abort(); }
void plat_thread_set_priority(uintptr_t handle, int prio) { (void)handle; (void)prio; abort(); }
void plat_thread_set_core_mask(uintptr_t handle, uint64_t mask) { (void)handle; (void)mask; abort(); }
uint64_t plat_horizon_host_mask(uint64_t mask) { (void)mask; return 0; }
#ifdef _WIN32
void plat_thread_perf_core(int role) { (void)role; abort(); }
#endif
void plat_commit(uint64_t addr, uint64_t size) { abort(); }
void plat_decommit(uint64_t addr, uint64_t size) { (void)addr; (void)size; abort(); }
const char *plat_symbol(uint64_t pc, uint64_t *offset) { abort(); }
void plat_print_backtrace(void) { abort(); }
void crash_handler_install(void) { abort(); }
void guest_call(Cpu *c, uint64_t addr) { abort(); }
int ipc_handle_request(Cpu *c, uint32_t handle) { abort(); }
uint32_t ipc_connect_named_port(const char *name) { abort(); }
const char *hle_name_at(uint64_t pc) { (void)pc; return NULL; }
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) { (void)pc; (void)offset; return NULL; }
void fn_enter_dump(void) {}
void *hle_alloc(size_t n) { return calloc(1, n); }

uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static uint32_t mutex_word, condition_word;
static KThread waiter;
static int contended;
static int hold_ms_after_signal;
static void *signal_waiter(void *unused) {
    (void)unused;
    // Wait until the real waiter has atomically released its mutex and joined
    // the condition queue; do not depend on a scheduling delay in the test.
    for (;;) {
        pthread_mutex_lock(&g_klock);
        bool ready = g_waitlist == &waiter && waiter.wait_kind == WAIT_CONDVAR;
        if (ready && contended) mutex_word = 0x222;
        pthread_mutex_unlock(&g_klock);
        if (ready) break;
        sched_yield();
    }
    svc_signal_process_wide_key((uint64_t)&condition_word, 1);
    if (contended) {
        if (hold_ms_after_signal > 0) {
            // Hold the mutex well past the waiter's original condvar timeout:
            // under Horizon OS, once signaled into WAIT_MUTEX, timeout must NOT abort acquisition.
            struct timespec ts = {0, (long)hold_ms_after_signal * 1000000L};
            nanosleep(&ts, NULL);
        }
        pthread_mutex_lock(&g_klock);
        assert(waiter.wait_kind == WAIT_MUTEX);
        mutex_release((uint64_t)&mutex_word);
        pthread_mutex_unlock(&g_klock);
    }
    return NULL;
}

// The address arbiter's read-modify-writes race user space's own updates of the word (exclusive load / store, no
// kernel lock); this thread is that user space.
static uint32_t arbiter_word;
static volatile int arbiter_stop;
static unsigned long arbiter_adds;
static void *arbiter_adder(void *unused) {
    (void)unused;
    while (!arbiter_stop) { __atomic_fetch_add(&arbiter_word, 2, __ATOMIC_SEQ_CST); arbiter_adds++; }
    return NULL;
}

int main(void) {
    waiter.handle = 0x130;
    waiter.prio = 46;
    pthread_cond_init(&waiter.cond, NULL);
    t_cur = &waiter;
    for (int i = 0; i < 40; i++) {
        mutex_word = waiter.handle;
        uint32_t r = svc_wait_process_wide_key((uint64_t)&mutex_word,
            (uint64_t)&condition_word, waiter.handle, i ? 1000000 : 0);
        assert(r == R_TIMEOUT && mutex_word == 0 && condition_word == 0 && g_waitlist == NULL);
        // This is what the real SDK does after receiving R_TIMEOUT. The old
        // kernel had already taken ownership, so this would fail/deadlock.
        assert(mutex_acquire_or_mark((uint64_t)&mutex_word, waiter.handle));
        mutex_release((uint64_t)&mutex_word);
    }
    for (contended = 0; contended <= 1; contended++) {
        hold_ms_after_signal = 0;
        mutex_word = waiter.handle;
        pthread_t signaler;
        assert(pthread_create(&signaler, NULL, signal_waiter, NULL) == 0);
        uint32_t r = svc_wait_process_wide_key((uint64_t)&mutex_word,
            (uint64_t)&condition_word, waiter.handle, -1);
        assert(r == R_OK && mutex_word == waiter.handle && g_waitlist == NULL);
        pthread_join(signaler, NULL);
        mutex_release((uint64_t)&mutex_word);
    }
    {   // Timed condvar wait signaled into WAIT_MUTEX while mutex is held past the original timeout:
        // Horizon cancels the condvar timer upon transition to WAIT_MUTEX, so the signal is NOT lost
        // and the waiter returns R_OK owning the mutex once released.
        contended = 1;
        hold_ms_after_signal = 35;  // > 10 ms condvar timeout
        mutex_word = waiter.handle;
        pthread_t signaler;
        assert(pthread_create(&signaler, NULL, signal_waiter, NULL) == 0);
        uint32_t r = svc_wait_process_wide_key((uint64_t)&mutex_word,
            (uint64_t)&condition_word, waiter.handle, 10000000);
        assert(r == R_OK && mutex_word == waiter.handle && condition_word == 0 && g_waitlist == NULL);
        pthread_join(signaler, NULL);
        mutex_release((uint64_t)&mutex_word);
        hold_ms_after_signal = 0;
    }
    {   // A pending CancelSynchronization is for WaitSynchronization only: a condition variable wait and a polling
        // WaitSynchronization (timeout 0) leave it, the next blocking WaitSynchronization returns cancelled.
        KObject *ev = calloc(1, sizeof *ev);
        ev->type = KOBJ_EVENT;
        uint32_t h = kernel_new_handle(ev);
        int32_t idx = -1;
        waiter.cancel = true;
        mutex_word = waiter.handle;
        uint32_t r = svc_wait_process_wide_key((uint64_t)&mutex_word, (uint64_t)&condition_word, waiter.handle, 1000000);
        assert(r == R_TIMEOUT && waiter.cancel);
        assert(svc_wait_synchronization((uint64_t)&h, 1, 0, &idx) == R_TIMEOUT && waiter.cancel);
        assert(svc_wait_synchronization((uint64_t)&h, 1, -1, &idx) == R_CANCELLED && !waiter.cancel);
    }
    {   // Address arbiter updates are atomic against user space: none of its changes to the word are lost.
        pthread_t adder;
        pthread_create(&adder, NULL, arbiter_adder, NULL);
        long kernel_delta = 0;
        for (int i = 0; i < 300000; i++) {
            // decrement if less than (timeout 0: the decrement, then the timeout)
            if (svc_wait_for_address((uint64_t)&arbiter_word, ARB_DEC_WAIT_LESS, INT32_MAX, 0) == R_TIMEOUT) kernel_delta--;
            // increment if equal
            int32_t v = (int32_t)__atomic_load_n(&arbiter_word, __ATOMIC_SEQ_CST);
            if (svc_signal_to_address((uint64_t)&arbiter_word, ARB_SIGNAL_INC_EQ, v, 0) == R_OK) kernel_delta++;
        }
        arbiter_stop = 1;
        pthread_join(adder, NULL);
        assert(arbiter_word == (uint32_t)(2 * arbiter_adds + kernel_delta));
    }
    pthread_cond_destroy(&waiter.cond);
    puts("PASS: timeout returns unlocked and clears key; repeated SDK reacquire; signal returns owned; contended "
         "ownership transfer; timed signal -> WAIT_MUTEX untimed handoff; cancel kept for WaitSynchronization; "
         "atomic address arbiter updates");
    return 0;
}
