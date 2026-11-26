// Horizon OS fiber HLE (nn::os::InitializeFiber / FinalizeFiber / SwitchToFiber / GetCurrentFiber).
// Guest SwitchToFiber cannot swap the host x86-64/arm64 C call stack behind recompiled functions, so each guest
// FiberType is backed by a host OS fiber (Win32 Fiber on Windows; cooperative pthread coroutine on POSIX) while guest
// callee-saved Cpu registers and guest sp are preserved on each fiber's own host stack across switches.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../kernel.h"

enum {
    FIBER_STATE_NOT_INIT = 0,
    FIBER_STATE_INITIALIZED = 1,
    FIBER_STATE_RUNNING = 2,
    FIBER_STATE_TERMINATED = 4,
};

// Offsets inside NintendoSDK nn::os::FiberType (total size 0x58 bytes).
enum {
    FT_STATE = 0x20,
    FT_ALIASED = 0x21,
    FT_FUNCTION = 0x28,
    FT_ARG = 0x30,
    FT_STACK = 0x38,
    FT_ALIASED_STACK = 0x40,
    FT_STACK_SIZE = 0x48,
    FT_CONTEXT = 0x50,
};

// Offsets inside NintendoSDK nn::os::ThreadType (via TPIDRRO_EL0 + 0x1f8).
enum {
    TT_CURRENT_FIBER = 0x70,
    TT_DEFAULT_FIBER = 0x78,
};

typedef struct HostFiber {
    uint64_t guest;
    void *host;
} HostFiber;

typedef struct ThreadFiberCtx {
    void *root_host;
    uint64_t cur_guest;
    bool unwinding;
} ThreadFiberCtx;

typedef struct FiberSavedRegs {
    uint64_t sp;
    uint64_t x[12];  // x19..x30
    __uint128_t v[8];  // v8..v15
    uint64_t nzcv, fpcr, fpsr;
} FiberSavedRegs;

static pthread_mutex_t g_fiber_mu = PTHREAD_MUTEX_INITIALIZER;
static HostFiber **g_fibers;
static size_t g_nfibers, g_capfibers;
static __thread ThreadFiberCtx t_fctx;
static int g_fiber_hooks_installed;

static void fiber_unwind_to_root(void) {
    if (!t_fctx.root_host || plat_fiber_is_thread_root()) return;
    t_fctx.unwinding = true;
    t_fctx.cur_guest = 0;
    plat_fiber_switch(t_fctx.root_host);
}

static void fiber_thread_cleanup(void) {
    t_fctx.cur_guest = 0;
    t_fctx.unwinding = false;
    if (t_fctx.root_host) {
        plat_fiber_unconvert_thread();
        t_fctx.root_host = NULL;
    }
}

static void fiber_ensure_hooks(void) {
    if (__atomic_load_n(&g_fiber_hooks_installed, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&g_fiber_hooks_installed, 1, __ATOMIC_ACQ_REL) == 0) {
        kernel_fiber_hooks(fiber_unwind_to_root, fiber_thread_cleanup);
    }
}

static inline uint64_t thread_type_ptr(const Cpu *c) {
    if (!c || !c->tpidrro) return 0;
    uint64_t tt = *(const uint64_t *)(uintptr_t)(c->tpidrro + 0x1f8);
    return tt ? tt : c->tpidrro;
}

static inline void fiber_save_regs(FiberSavedRegs *s, const Cpu *c) {
    s->sp = c->sp;
    memcpy(s->x, &c->x[19], sizeof s->x);
    memcpy(s->v, &c->v[8], sizeof s->v);
    s->nzcv = c->nzcv;
    s->fpcr = c->fpcr;
    s->fpsr = c->fpsr;
}

static inline void fiber_restore_regs(Cpu *c, const FiberSavedRegs *s) {
    c->sp = s->sp;
    memcpy(&c->x[19], s->x, sizeof s->x);
    memcpy(&c->v[8], s->v, sizeof s->v);
    c->nzcv = s->nzcv;
    c->fpcr = s->fpcr;
    c->fpsr = s->fpsr;
    c->excl_addr = ~0ull;
}

static HostFiber *fiber_lookup_locked(uint64_t guest, size_t *idx_out) {
    for (size_t i = 0; i < g_nfibers; i++) {
        if (g_fibers[i]->guest == guest) {
            if (idx_out) *idx_out = i;
            return g_fibers[i];
        }
    }
    return NULL;
}

static HostFiber *fiber_lookup(uint64_t guest) {
    pthread_mutex_lock(&g_fiber_mu);
    HostFiber *hf = fiber_lookup_locked(guest, NULL);
    pthread_mutex_unlock(&g_fiber_mu);
    return hf;
}

static void fiber_insert(HostFiber *hf) {
    pthread_mutex_lock(&g_fiber_mu);
    size_t idx = 0;
    HostFiber *old = fiber_lookup_locked(hf->guest, &idx);
    if (old) {
        g_fibers[idx] = hf;
        pthread_mutex_unlock(&g_fiber_mu);
        plat_fiber_delete(old->host);
        free(old);
        return;
    }
    if (g_nfibers == g_capfibers) {
        size_t ncap = g_capfibers ? g_capfibers * 2 : 32;
        HostFiber **nv = realloc(g_fibers, ncap * sizeof *nv);
        if (!nv) FATAL("out of memory growing fiber table\n");
        g_fibers = nv;
        g_capfibers = ncap;
    }
    g_fibers[g_nfibers++] = hf;
    pthread_mutex_unlock(&g_fiber_mu);
}

static HostFiber *fiber_remove(uint64_t guest) {
    pthread_mutex_lock(&g_fiber_mu);
    size_t idx = 0;
    HostFiber *hf = fiber_lookup_locked(guest, &idx);
    if (hf) g_fibers[idx] = g_fibers[--g_nfibers];
    pthread_mutex_unlock(&g_fiber_mu);
    return hf;
}

static void fiber_switch_host(Cpu *c, uint64_t from_guest, uint64_t to_guest, void *to_host, uint8_t from_next_state) {
    uint64_t tt = thread_type_ptr(c);
    if (from_guest) {
        *(uint8_t *)(uintptr_t)(from_guest + FT_STATE) = from_next_state;
        *(uint64_t *)(uintptr_t)(from_guest + FT_CONTEXT) = c->sp;
    }
    if (to_guest) *(uint8_t *)(uintptr_t)(to_guest + FT_STATE) = FIBER_STATE_RUNNING;
    t_fctx.cur_guest = to_guest;
    if (tt) {
        *(uint64_t *)(uintptr_t)(tt + TT_CURRENT_FIBER) = to_guest;
        if (!to_guest) *(uint64_t *)(uintptr_t)(tt + TT_DEFAULT_FIBER) = 0;
    }
    plat_fiber_switch(to_host);
    if (t_fctx.unwinding) {
        t_fctx.unwinding = false;
        rt_unwind_point();
    }
}

static void fiber_trampoline(void *arg) {
    HostFiber *hf = (HostFiber *)arg;
    uint64_t self = hf->guest;
    Cpu *c = kernel_current_cpu();
    if (!c) FATAL("[fiber] trampoline entered without guest Cpu\n");

    uint64_t fn = *(const uint64_t *)(uintptr_t)(self + FT_FUNCTION);
    uint64_t farg = *(const uint64_t *)(uintptr_t)(self + FT_ARG);
    uint64_t stack = *(const uint64_t *)(uintptr_t)(self + FT_STACK);
    uint64_t stack_sz = *(const uint64_t *)(uintptr_t)(self + FT_STACK_SIZE);

    c->sp = (stack + stack_sz) & ~15ull;
    c->x[0] = farg;
    c->x[29] = 0;
    c->x[30] = 0;
    c->excl_addr = ~0ull;
    rt_set_fpcr(0);

    guest_call(c, fn);

    if (g_rt_unwind) fiber_unwind_to_root();

    c = kernel_current_cpu();
    uint64_t next_guest = c->x[0];
    void *next_host = t_fctx.root_host;
    if (next_guest) {
        if (*(const uint8_t *)(uintptr_t)(next_guest + FT_STATE) != FIBER_STATE_INITIALIZED)
            FATAL("[fiber] fiber %llx returned invalid next fiber %llx\n", (unsigned long long)self,
                  (unsigned long long)next_guest);
        HostFiber *nh = fiber_lookup(next_guest);
        if (!nh || !nh->host) FATAL("[fiber] missing host handle for fiber %llx\n", (unsigned long long)next_guest);
        next_host = nh->host;
    }
    fiber_switch_host(c, self, next_guest, next_host, FIBER_STATE_TERMINATED);
    FATAL("[fiber] resumed terminated fiber %llx\n", (unsigned long long)self);
}

// void nn::os::InitializeFiber(FiberType *fiber, FiberFunction fn, void *arg, void *stack, size_t stackSize, int flags)
HLE_FUNC("_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi", fiber_initialize) {
    fiber_ensure_hooks();
    uint64_t fiber = c->x[0], fn = c->x[1], arg = c->x[2], stack = c->x[3], stack_sz = c->x[4];
    if (!fiber) FATAL("[fiber] InitializeFiber(NULL)\n");
    if (stack && stack_sz) plat_commit(stack, stack_sz);

    *(uint8_t *)(uintptr_t)(fiber + FT_STATE) = FIBER_STATE_INITIALIZED;
    *(uint8_t *)(uintptr_t)(fiber + FT_ALIASED) = 0;
    *(uint64_t *)(uintptr_t)(fiber + FT_FUNCTION) = fn;
    *(uint64_t *)(uintptr_t)(fiber + FT_ARG) = arg;
    *(uint64_t *)(uintptr_t)(fiber + FT_STACK) = stack;
    *(uint64_t *)(uintptr_t)(fiber + FT_ALIASED_STACK) = stack;
    *(uint64_t *)(uintptr_t)(fiber + FT_STACK_SIZE) = stack_sz;
    *(uint64_t *)(uintptr_t)(fiber + FT_CONTEXT) = (stack + stack_sz) & ~15ull;

    HostFiber *hf = calloc(1, sizeof *hf);
    if (!hf) FATAL("out of memory allocating HostFiber\n");
    hf->guest = fiber;
    hf->host = plat_fiber_create(16u << 20, fiber_trampoline, hf);
    if (!hf->host) FATAL("[fiber] plat_fiber_create failed for %llx\n", (unsigned long long)fiber);
    fiber_insert(hf);
    if (ENV("LARECOMP_LOG_FIBER"))
        LOG("[fiber] init %llx fn=%llx stack=%llx+%llx\n", (unsigned long long)fiber, (unsigned long long)fn,
            (unsigned long long)stack, (unsigned long long)stack_sz);
}

// void nn::os::FinalizeFiber(FiberType *fiber)
HLE_FUNC("_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE", fiber_finalize) {
    uint64_t fiber = c->x[0];
    if (!fiber) return;
    HostFiber *hf = fiber_remove(fiber);
    if (hf) {
        if (t_fctx.cur_guest != fiber) plat_fiber_delete(hf->host);
        free(hf);
    }
    *(uint8_t *)(uintptr_t)(fiber + FT_ALIASED) = 0;
    *(uint64_t *)(uintptr_t)(fiber + FT_ALIASED_STACK) = *(const uint64_t *)(uintptr_t)(fiber + FT_STACK);
    *(uint8_t *)(uintptr_t)(fiber + FT_STATE) = FIBER_STATE_NOT_INIT;
    if (ENV("LARECOMP_LOG_FIBER")) LOG("[fiber] finalize %llx\n", (unsigned long long)fiber);
}

// void nn::os::SwitchToFiber(FiberType *fiber)
HLE_FUNC("_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE", fiber_switch) {
    fiber_ensure_hooks();
    if (!t_fctx.root_host) {
        t_fctx.root_host = plat_fiber_convert_thread();
        if (!t_fctx.root_host) FATAL("[fiber] plat_fiber_convert_thread failed\n");
    }
    uint64_t from_guest = t_fctx.cur_guest;
    uint64_t to_guest = c->x[0];
    if (from_guest == to_guest) {
        c->x[0] = 0;
        return;
    }

    void *to_host = t_fctx.root_host;
    if (to_guest) {
        uint8_t st = *(const uint8_t *)(uintptr_t)(to_guest + FT_STATE);
        if (st != FIBER_STATE_INITIALIZED)
            FATAL("[fiber] SwitchToFiber(%llx) invalid state %u\n", (unsigned long long)to_guest, st);
        HostFiber *th = fiber_lookup(to_guest);
        if (!th || !th->host) FATAL("[fiber] SwitchToFiber(%llx): unknown fiber\n", (unsigned long long)to_guest);
        to_host = th->host;
    }

    FiberSavedRegs saved;
    fiber_save_regs(&saved, c);
    fiber_switch_host(c, from_guest, to_guest, to_host, FIBER_STATE_INITIALIZED);

    Cpu *now_cpu = kernel_current_cpu();
    if (now_cpu && now_cpu != c) {
        LOG("[fiber] warning: fiber %llx migrated OS threads (%p -> %p)\n",
            (unsigned long long)from_guest, (void *)c, (void *)now_cpu);
        fiber_restore_regs(now_cpu, &saved);
    }
    fiber_restore_regs(c, &saved);
    c->x[0] = 0;
}

// nn::os::FiberType *nn::os::GetCurrentFiber(void)
HLE_FUNC("_ZN2nn2os15GetCurrentFiberEv", fiber_get_current) {
    c->x[0] = t_fctx.cur_guest;
}

RT_ON_RESET(fiber_reset) {
    pthread_mutex_lock(&g_fiber_mu);
    for (size_t i = 0; i < g_nfibers; i++) {
        plat_fiber_delete(g_fibers[i]->host);
        free(g_fibers[i]);
    }
    free(g_fibers);
    g_fibers = NULL;
    g_nfibers = 0;
    g_capfibers = 0;
    pthread_mutex_unlock(&g_fiber_mu);
    t_fctx.cur_guest = 0;
    t_fctx.unwinding = false;
}
