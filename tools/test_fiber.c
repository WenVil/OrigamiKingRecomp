// Host unit test for runtime/hle/fiber.c (Win32 Fiber / POSIX coroutine HLE):
// tests InitializeFiber, SwitchToFiber, nested A -> B -> A -> Main switching, next-fiber return,
// GetCurrentFiber & ThreadType+0x70, callee-saved Cpu registers (x19..x30, v8..v15, sp, nzcv), FinalizeFiber
// reuse, and in-place reboot unwind from a nested fiber back to the root thread stack.
#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/hle.h"
#undef HLE_FUNC
#define HLE_FUNC(sym, fn) static void fn(Cpu *c)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)

static Cpu g_cpu;
static uint8_t g_tls[0x200];
static jmp_buf g_unwind_jb;
static void (*g_unwind_fn)(void);
static void (*g_cleanup_fn)(void);
volatile int g_rt_unwind;

Cpu *kernel_current_cpu(void) { return &g_cpu; }
void kernel_fiber_hooks(void (*unwind_fn)(void), void (*cleanup_fn)(void)) {
    g_unwind_fn = unwind_fn;
    g_cleanup_fn = cleanup_fn;
}
void rt_unwind_point(void) {
    if (g_rt_unwind) {
        if (g_unwind_fn) g_unwind_fn();
        longjmp(g_unwind_jb, 1);
    }
}
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void rt_fatal_trace(void) { abort(); }
bool rt_fault_watch(uint64_t a, uint64_t p) { (void)a; (void)p; return false; }
void rt_crash_explain(char *o, size_t n, const char *l) { (void)o; (void)n; (void)l; }
const char *rt_host_fn_name(uint64_t p, uint64_t *o) { (void)p; (void)o; return NULL; }
void rt_fault_report(const char *w, uint64_t a, uint64_t p, uint64_t l) { (void)w; (void)a; (void)p; (void)l; abort(); }

typedef struct GuestFrame { uint8_t bytes[0x60]; } GuestFrame;
typedef uint64_t (*GuestFiberEntry)(Cpu *c, uint64_t arg);
typedef struct { uint64_t addr; GuestFiberEntry fn; } MockEntry;
static MockEntry g_entries[8];
static int g_nentries;

void guest_call(Cpu *c, uint64_t addr) {
    for (int i = 0; i < g_nentries; i++) {
        if (g_entries[i].addr == addr) {
            c->x[0] = g_entries[i].fn(c, c->x[0]);
            return;
        }
    }
    abort();
}

#include "../runtime/hle/fiber.c"

static void clobber_volatiles_and_callee_saved(Cpu *c, uint64_t tag) {
    for (int i = 19; i <= 29; i++) c->x[i] = tag + (uint64_t)i;
    for (int i = 8; i <= 15; i++) c->v[i] = ((__uint128_t)(tag + 100 + i) << 64) | (tag + i);
    c->nzcv = 0x50000000ull;
    c->fpcr = 0x11;
    c->fpsr = 0x22;
}

static void init_fiber(uint8_t *fib, uint64_t fn_addr, uint64_t arg, void *stack, size_t stack_sz) {
    g_cpu.x[0] = (uint64_t)(uintptr_t)fib;
    g_cpu.x[1] = fn_addr;
    g_cpu.x[2] = arg;
    g_cpu.x[3] = (uint64_t)(uintptr_t)stack;
    g_cpu.x[4] = (uint64_t)stack_sz;
    g_cpu.x[5] = 0;
    fiber_initialize(&g_cpu);
}

static void switch_to(void *fib) {
    g_cpu.x[0] = (uint64_t)(uintptr_t)fib;
    fiber_switch(&g_cpu);
}

static void finalize_fiber(void *fib) {
    g_cpu.x[0] = (uint64_t)(uintptr_t)fib;
    fiber_finalize(&g_cpu);
}

static uint64_t current_fiber(void) {
    fiber_get_current(&g_cpu);
    return g_cpu.x[0];
}

static uint8_t g_fibA[0x60], g_fibB[0x60], g_fibC[0x60];
static int g_trace[16];
static int g_trace_n;
static uint8_t *g_stackA, *g_stackB, *g_stackC;

static uint64_t fn_A(Cpu *c, uint64_t arg) {
    assert(arg == 0x1111);
    assert(current_fiber() == (uint64_t)(uintptr_t)g_fibA);
    assert(*(uint64_t *)(g_tls + TT_CURRENT_FIBER) == (uint64_t)(uintptr_t)g_fibA);
    assert(c->sp >= (uint64_t)(uintptr_t)g_stackA && c->sp <= (uint64_t)(uintptr_t)g_stackA + 0x10000);
    g_trace[g_trace_n++] = 1;

    // Seed callee-saved registers before switching to B, then check they survive B's clobbering.
    uint64_t my_sp = c->sp - 0x40;
    c->sp = my_sp;
    for (int i = 19; i <= 30; i++) c->x[i] = 0xA0000000ull + (uint64_t)i;
    for (int i = 8; i <= 15; i++) c->v[i] = ((__uint128_t)(0xA100 + i) << 64) | (0xA200 + i);
    c->nzcv = 0xA0000000ull;

    switch_to(g_fibB);

    assert(current_fiber() == (uint64_t)(uintptr_t)g_fibA);
    assert(c->sp == my_sp);
    for (int i = 19; i <= 30; i++) assert(c->x[i] == 0xA0000000ull + (uint64_t)i);
    for (int i = 8; i <= 15; i++) assert(c->v[i] == (((__uint128_t)(0xA100 + i) << 64) | (0xA200 + i)));
    assert(c->nzcv == 0xA0000000ull);
    g_trace[g_trace_n++] = 4;

    // Return NULL -> automatically switches back to Main root fiber.
    return 0;
}

static uint64_t fn_B(Cpu *c, uint64_t arg) {
    assert(arg == 0x2222);
    assert(current_fiber() == (uint64_t)(uintptr_t)g_fibB);
    assert(c->sp >= (uint64_t)(uintptr_t)g_stackB && c->sp <= (uint64_t)(uintptr_t)g_stackB + 0x10000);
    g_trace[g_trace_n++] = 2;

    clobber_volatiles_and_callee_saved(c, 0xB0000000ull);
    switch_to(NULL);  // Yield directly back to Main root fiber while A stays suspended!

    assert(current_fiber() == (uint64_t)(uintptr_t)g_fibB);
    assert(c->nzcv == 0x50000000ull);
    g_trace[g_trace_n++] = 3;

    // Terminate B by returning Fiber A (non-NULL successor).
    clobber_volatiles_and_callee_saved(c, 0xBB000000ull);
    return (uint64_t)(uintptr_t)g_fibA;
}

static uint64_t fn_unwind(Cpu *c, uint64_t arg) {
    (void)c; (void)arg;
    g_rt_unwind = 1;
    rt_unwind_point();
    abort();
    return 0;
}

int main(void) {
    g_stackA = calloc(1, 0x10000);
    g_stackB = calloc(1, 0x10000);
    g_stackC = calloc(1, 0x10000);
    assert(g_stackA && g_stackB && g_stackC);

    g_entries[g_nentries++] = (MockEntry){0x7000100000ull, fn_A};
    g_entries[g_nentries++] = (MockEntry){0x7000200000ull, fn_B};
    g_entries[g_nentries++] = (MockEntry){0x7000300000ull, fn_unwind};

    memset(&g_cpu, 0, sizeof g_cpu);
    memset(g_tls, 0, sizeof g_tls);
    g_cpu.tpidrro = (uint64_t)(uintptr_t)g_tls;
    *(uint64_t *)(g_tls + 0x1f8) = (uint64_t)(uintptr_t)g_tls;

    for (int iter = 0; iter < 16; iter++) {
        memset(g_fibA, 0xCD, sizeof g_fibA);
        memset(g_fibB, 0xCD, sizeof g_fibB);
        // Canary byte right past sizeof(FiberType) = 0x58 must stay untouched!
        g_fibA[0x58] = 0x5A;
        g_fibB[0x58] = 0x5A;
        g_trace_n = 0;

        init_fiber(g_fibA, 0x7000100000ull, 0x1111, g_stackA, 0x10000);
        init_fiber(g_fibB, 0x7000200000ull, 0x2222, g_stackB, 0x10000);
        assert(g_fibA[FT_STATE] == FIBER_STATE_INITIALIZED);
        assert(*(uint64_t *)(g_fibA + FT_ALIASED_STACK) == (uint64_t)(uintptr_t)g_stackA);
        assert(g_fibA[0x58] == 0x5A && g_fibB[0x58] == 0x5A);

        g_cpu.sp = 0x7200010000ull;
        for (int i = 19; i <= 29; i++) g_cpu.x[i] = 0x1000ull + (uint64_t)i;
        for (int i = 8; i <= 15; i++) g_cpu.v[i] = 0x2000ull + (uint64_t)i;
        g_cpu.nzcv = 0x80000000ull;

        assert(current_fiber() == 0);
        switch_to(g_fibA);  // Main -> A -> B -> Main (yielded from B)
        assert(current_fiber() == 0);
        assert(*(uint64_t *)(g_tls + TT_CURRENT_FIBER) == 0);
        assert(g_cpu.sp == 0x7200010000ull);
        for (int i = 19; i <= 29; i++) assert(g_cpu.x[i] == 0x1000ull + (uint64_t)i);
        for (int i = 8; i <= 15; i++) assert(g_cpu.v[i] == 0x2000ull + (uint64_t)i);
        assert(g_cpu.nzcv == 0x80000000ull);
        assert(g_trace_n == 2 && g_trace[0] == 1 && g_trace[1] == 2);
        assert(g_fibA[FT_STATE] == FIBER_STATE_INITIALIZED);
        assert(g_fibB[FT_STATE] == FIBER_STATE_INITIALIZED);

        switch_to(g_fibB);  // Main -> B -> (B returns fibA) -> A -> (A returns NULL) -> Main
        assert(current_fiber() == 0);
        assert(g_cpu.sp == 0x7200010000ull);
        for (int i = 19; i <= 29; i++) assert(g_cpu.x[i] == 0x1000ull + (uint64_t)i);
        assert(g_trace_n == 4 && g_trace[2] == 3 && g_trace[3] == 4);
        assert(g_fibA[FT_STATE] == FIBER_STATE_TERMINATED);
        assert(g_fibB[FT_STATE] == FIBER_STATE_TERMINATED);

        finalize_fiber(g_fibA);
        finalize_fiber(g_fibB);
        assert(g_fibA[FT_STATE] == FIBER_STATE_NOT_INIT);
        assert(g_fibB[FT_STATE] == FIBER_STATE_NOT_INIT);
        assert(g_fibA[0x58] == 0x5A && g_fibB[0x58] == 0x5A);
    }

    // Verify in-place reboot unwind from a child fiber safely jumps to the root thread setjmp point.
    init_fiber(g_fibC, 0x7000300000ull, 0, g_stackC, 0x10000);
    if (!setjmp(g_unwind_jb)) {
        switch_to(g_fibC);
        assert(!"expected unwind back to root");
    }
    g_rt_unwind = 0;
    assert(plat_fiber_is_thread_root());
    fiber_reset();
    assert(g_cleanup_fn);
    g_cleanup_fn();

    free(g_stackA);
    free(g_stackB);
    free(g_stackC);
    puts("PASS: nn::os::Fiber lifecycle, A->B->Main->B->A->Main nested switch, callee-saved regs, reuse, and reboot unwind");
    return 0;
}
