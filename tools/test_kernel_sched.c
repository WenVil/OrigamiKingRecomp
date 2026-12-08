// Host unit tests for Horizon OS core-mask, NPDM AllowedCpuIdBitmask, and priority scheduling.
// Links against the real platform layer (windows.c / linux.c / macos.c) and includes kernel.c directly
// so real OS affinity masks, thread priorities, and SVC validation paths are exercised end-to-end.
#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/kernel.c"
#undef NDEBUG
#include <assert.h>
#include <stdatomic.h>

// Minimal host runtime symbols required by kernel.c and platform/*.c in this standalone test.
Module g_modules[4];
int g_nmodules;
uint32_t vi_vsync_handle(void) { abort(); }
void rt_fatal_trace(void) { abort(); }
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void rt_crash_explain(char *out, size_t n, const char *log_path) {
    (void)log_path;
    if (out && n) out[0] = 0;
}
void rt_fault_report(const char *what, uint64_t fa, uint64_t pc, uint64_t lr) {
    fprintf(stderr, "fault %s fa=%llx pc=%llx lr=%llx\n", what, (unsigned long long)fa,
            (unsigned long long)pc, (unsigned long long)lr);
    abort();
}
bool rt_fault_watch(uint64_t fa, uint64_t pc) { (void)fa; (void)pc; return false; }
void crash_handler_install(void) {}
int ipc_handle_request(Cpu *c, uint32_t handle) { (void)c; (void)handle; abort(); }
uint32_t ipc_connect_named_port(const char *name) { (void)name; abort(); }
const char *hle_name_at(uint64_t pc) { (void)pc; return NULL; }
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) { (void)pc; (void)offset; return NULL; }
void fn_enter_dump(void) {}
void *hle_alloc(size_t n) { return calloc(1, n); }

// Guest entry dispatcher for real threads launched via svcCreateThread + svcStartThread.
typedef void (*TestEntryFn)(Cpu *c);
static TestEntryFn g_test_entries[16];
void guest_call(Cpu *c, uint64_t addr) {
    assert(addr >= 1 && addr < 16 && g_test_entries[addr]);
    g_test_entries[addr](c);
}

static uint8_t g_fake_stacks[8][65536];

static uint32_t invoke_svc(Cpu *c, uint32_t imm) {
    svc_impl(c, imm, 0x7000001000ull);
    return (uint32_t)c->x[0];
}

static uint32_t make_guest_thread(uint64_t entry_id, uint64_t arg, int stack_idx, int prio, int core, uint32_t *out_h) {
    Cpu c = {0};
    c.x[1] = entry_id;
    c.x[2] = arg;
    c.x[3] = (uint64_t)(uintptr_t)(g_fake_stacks[stack_idx] + sizeof g_fake_stacks[stack_idx]);
    c.x[4] = (uint64_t)(int64_t)prio;
    c.x[5] = (uint64_t)(int64_t)core;
    uint32_t r = invoke_svc(&c, 0x08);
    if (out_h) *out_h = (uint32_t)c.x[1];
    return r;
}

static uint32_t start_guest_thread(uint32_t h) {
    Cpu c = {0};
    c.x[0] = h;
    return invoke_svc(&c, 0x09);
}

static void join_guest_thread(uint32_t h) {
    KObject *o = handle_get(h);
    assert(o && o->type == KOBJ_THREAD);
    KThread *t = (KThread *)o;
    for (;;) {
        pthread_mutex_lock(&g_klock);
        bool done = t->finished;
        pthread_mutex_unlock(&g_klock);
        if (done) break;
        struct timespec ts = {0, 1000000L};
        nanosleep(&ts, NULL);
    }
#ifdef _WIN32
    assert(guest_thread_join(t->host));
#else
    assert(pthread_join(t->host, NULL) == 0);
#endif
}

// ---- Test 1: svcGetInfo(0) & NPDM AllowedCpuIdBitmask
static void test_npdm_core_mask(void) {
    Cpu c = {0};
    c.x[1] = 0;  // InfoType_AllowedCpuIdBitmask
    assert(invoke_svc(&c, 0x29) == R_OK);
    assert(c.x[1] == 0x7ull);  // Default without NPDM is 0x7 (cores 0..2), never 0xF.

    // Custom NPDM mask: e.g., cores {0, 2} with default core 2.
    kernel_set_npdm_core_mask(0x5ull, 2);
    c.x[1] = 0;
    assert(invoke_svc(&c, 0x29) == R_OK && c.x[1] == 0x5ull);

    uint32_t h = 0;
    assert(make_guest_thread(1, 0, 0, 44, -2, &h) == R_OK);
    int32_t ideal = 99;
    uint64_t mask = 0;
    assert(svc_get_thread_core_mask(h, &ideal, &mask) == R_OK);
    assert(ideal == 2 && mask == 0x4ull);
    // Disallowed core 1 and core 3 must fail with R_INVALID_CORE_ID.
    assert(make_guest_thread(1, 0, 0, 44, 1, NULL) == R_INVALID_CORE_ID);
    assert(make_guest_thread(1, 0, 0, 44, 3, NULL) == R_INVALID_CORE_ID);

    // Restore Switch application standard 0x7, default core 0 (Origami King).
    kernel_set_npdm_core_mask(0x7ull, 0);
    c.x[1] = 0;
    assert(invoke_svc(&c, 0x29) == R_OK && c.x[1] == 0x7ull);
    assert(make_guest_thread(1, 0, 0, 44, 3, NULL) == R_INVALID_CORE_ID);
}

// ---- Test 2: svcSetThreadCoreMask / svcGetThreadCoreMask / svcSetThreadPriority SVC contract
static void test_svc_core_mask_validation(void) {
    uint32_t h = 0;
    assert(make_guest_thread(1, 0, 0, 44, 0, &h) == R_OK);
    int32_t ideal = -99;
    uint64_t mask = 0;
    assert(svc_get_thread_core_mask(h, &ideal, &mask) == R_OK);
    assert(ideal == 0 && mask == 0x1ull);

    // ideal == -1 (IdealCoreDontCare), mask = 0x7 (like FS_Load / SAVE_Task).
    assert(svc_set_thread_core_mask(h, -1, 0x7ull) == R_OK);
    assert(svc_get_thread_core_mask(h, &ideal, &mask) == R_OK);
    assert(ideal == -1 && mask == 0x7ull);

    // ideal == -2 (IdealCoreUseProcessValue) resets to default core 0, mask 0x1.
    assert(svc_set_thread_core_mask(h, -2, 0x7ull) == R_OK);
    assert(svc_get_thread_core_mask(h, &ideal, &mask) == R_OK);
    assert(ideal == 0 && mask == 0x1ull);

    // Explicit core 1, mask 0x2.
    assert(svc_set_thread_core_mask(h, 1, 0x2ull) == R_OK);
    assert(svc_get_thread_core_mask(h, &ideal, &mask) == R_OK);
    assert(ideal == 1 && mask == 0x2ull);

    // ideal == -3 (IdealCoreNoUpdate): valid when new mask still contains current ideal (1).
    assert(svc_set_thread_core_mask(h, -3, 0x6ull) == R_OK);
    assert(svc_get_thread_core_mask(h, &ideal, &mask) == R_OK);
    assert(ideal == 1 && mask == 0x6ull);

    // ideal == -3 rejected when new mask excludes current ideal (1).
    assert(svc_set_thread_core_mask(h, -3, 0x5ull) == R_INVALID_COMBINATION);

    // Invalid masks & ideal_core combinations.
    assert(svc_set_thread_core_mask(h, 0, 0x2ull) == R_INVALID_COMBINATION);
    assert(svc_set_thread_core_mask(h, 0, 0x0ull) == R_INVALID_COMBINATION);
    assert(svc_set_thread_core_mask(h, 3, 0x8ull) == R_INVALID_CORE_ID);
    assert(svc_set_thread_core_mask(h, -1, 0x8ull) == R_INVALID_CORE_ID);
    assert(svc_set_thread_core_mask(h, -4, 0x7ull) == R_INVALID_CORE_ID);

    // Priority bounds.
    assert(svc_set_thread_priority(h, -1) == R_INVALID_PRIORITY);
    assert(svc_set_thread_priority(h, 64) == R_INVALID_PRIORITY);
    assert(svc_set_thread_priority(h, 57) == R_OK);
}

// ---- Test 3: Same-core (mask == 0x1) non-parallelism + Dekker Store-Load + dynamic migration + priorities
#ifdef _WIN32
static volatile uint32_t g_dekker_x, g_dekker_y, g_dekker_r0, g_dekker_r1;
static _Atomic int g_dekker_phase;
static _Atomic int g_dekker_both_zero;
static _Atomic int g_core0_bad_cpu;
static _Atomic int g_core0_samples[2];
static _Atomic int g_seen_prio[2];
static _Atomic int g_migrate_stage;
static _Atomic uint32_t g_migrate_cpu_before, g_migrate_cpu_after, g_migrate_cpu_back;
static _Atomic int g_migrate_prio_after;
static uint32_t g_expected_lp0, g_expected_lp1;

static void entry_core0_dekker(Cpu *c) {
    int id = (int)c->x[0];
    atomic_store(&g_seen_prio[id], GetThreadPriority(GetCurrentThread()));

    // Verify both mask==0x1 threads stay strictly on expected_lp0 across 40,000 Dekker rounds.
    // On a single logical CPU, x86-64 Store-Load reordering (r0 == 0 && r1 == 0) is impossible.
    for (int round = 1; round <= 40000; round++) {
        if (GetCurrentProcessorNumber() != g_expected_lp0) atomic_fetch_add(&g_core0_bad_cpu, 1);
        atomic_fetch_add(&g_core0_samples[id], 1);

        if (id == 0) {
            g_dekker_x = 0;
            g_dekker_y = 0;
            g_dekker_r0 = 99;
            g_dekker_r1 = 99;
            atomic_store_explicit(&g_dekker_phase, round * 2 - 1, memory_order_release);
            // Non-atomic store followed by non-atomic load (no MFENCE).
            g_dekker_x = 1;
            __asm__ volatile("" ::: "memory");  // compiler barrier only; NO hardware fence!
            g_dekker_r0 = g_dekker_y;
            while (atomic_load_explicit(&g_dekker_phase, memory_order_acquire) != round * 2) SwitchToThread();
            if (g_dekker_r0 == 0 && g_dekker_r1 == 0) atomic_fetch_add(&g_dekker_both_zero, 1);
        } else {
            while (atomic_load_explicit(&g_dekker_phase, memory_order_acquire) != round * 2 - 1) SwitchToThread();
            g_dekker_y = 1;
            __asm__ volatile("" ::: "memory");  // compiler barrier only; NO hardware fence!
            g_dekker_r1 = g_dekker_x;
            atomic_store_explicit(&g_dekker_phase, round * 2, memory_order_release);
        }
    }

    // Dynamic core migration + priority update verification on thread 1.
    if (id == 1) {
        atomic_store(&g_migrate_cpu_before, GetCurrentProcessorNumber());
        atomic_store(&g_migrate_stage, 1);
        while (atomic_load(&g_migrate_stage) != 2) Sleep(1);
        // Yield once to let OS move us if needed, then verify new CPU and new priority.
        SwitchToThread();
        atomic_store(&g_migrate_cpu_after, GetCurrentProcessorNumber());
        atomic_store(&g_migrate_prio_after, GetThreadPriority(GetCurrentThread()));
        atomic_store(&g_migrate_stage, 3);
        while (atomic_load(&g_migrate_stage) != 4) Sleep(1);
        SwitchToThread();
        atomic_store(&g_migrate_cpu_back, GetCurrentProcessorNumber());
        atomic_store(&g_migrate_stage, 5);
    }
}

// ---- Test 4: Multi-core parallelism (mask 0x1 / 0x2 / 0x4 / 0x7) & same-core low-prio mutex handoff
static _Atomic int g_par_ready;
static _Atomic int g_par_done;
static _Atomic uint32_t g_par_cpu[3];
static _Atomic int g_multi_bad_mask;
static uint64_t g_host_mask_07;
static uint32_t g_handoff_mutex;
static _Atomic int g_handoff_locked;

static void entry_core_worker(Cpu *c) {
    int slot = (int)c->x[0];  // 0, 1, 2
    atomic_store(&g_par_cpu[slot], GetCurrentProcessorNumber());
    atomic_fetch_add(&g_par_ready, 1);
    // All 3 threads spin concurrently until all 3 arrive (would deadlock if pinned to same CPU without yield,
    // so when host has >= 3 LPs this proves true 3-core parallelism).
    uint64_t t0 = plat_now_ns();
    while (atomic_load(&g_par_ready) < 3) {
        if (plat_now_ns() - t0 > 2000000000ull) abort();
        if (plat_cpu_count() < 3) SwitchToThread();
    }
    atomic_store(&g_par_cpu[slot], GetCurrentProcessorNumber());
    atomic_fetch_add(&g_par_done, 1);
}

static void entry_multicore_worker(Cpu *c) {
    (void)c;
    for (int i = 0; i < 20000; i++) {
        uint32_t cpu = GetCurrentProcessorNumber();
        if (cpu >= 64 || !(g_host_mask_07 & (1ull << cpu))) atomic_fetch_add(&g_multi_bad_mask, 1);
        if ((i & 511) == 0) SwitchToThread();
    }
}

static void entry_low_prio_holder(Cpu *c) {
    // Runs on Core 0 at AS_Build priority (57 = LOWEST), acquires Horizon mutex, sleeps 5ms, releases it.
    (void)c;
    uint32_t my_h = t_cur->handle;
    assert(mutex_acquire_or_mark((uint64_t)&g_handoff_mutex, my_h));
    atomic_store(&g_handoff_locked, 1);
    Sleep(5);
    svc_arbitrate_unlock((uint64_t)&g_handoff_mutex);
}

static void entry_high_prio_waiter(Cpu *c) {
    // Runs on Core 0 at Main priority (44 = NORMAL), waits for low-prio holder via svcArbitrateLock:
    // proves zero starvation / priority-inversion deadlock on Core 0.
    (void)c;
    uint32_t my_h = t_cur->handle;
    while (!atomic_load(&g_handoff_locked)) SwitchToThread();
    for (;;) {
        uint32_t v = __atomic_load_n(&g_handoff_mutex, __ATOMIC_SEQ_CST);
        if (v == 0) {
            if (__atomic_compare_exchange_n(&g_handoff_mutex, &v, my_h, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                break;
        } else {
            uint32_t owner = v & ~WAITERS_BIT;
            if (!(v & WAITERS_BIT))
                __atomic_compare_exchange_n(&g_handoff_mutex, &v, owner | WAITERS_BIT, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            assert(svc_arbitrate_lock(owner, (uint64_t)&g_handoff_mutex, my_h) == R_OK);
            if ((__atomic_load_n(&g_handoff_mutex, __ATOMIC_SEQ_CST) & ~WAITERS_BIT) == my_h) break;
        }
    }
    svc_arbitrate_unlock((uint64_t)&g_handoff_mutex);
}

static void test_windows_affinity_and_priority(void) {
    DWORD_PTR proc = 0, sys = 0;
    assert(GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) && proc);
    int host_cpus = __builtin_popcountll((unsigned long long)proc);

    uint64_t m0 = plat_horizon_host_mask(0x1ull);
    uint64_t m1 = plat_horizon_host_mask(0x2ull);
    uint64_t m2 = plat_horizon_host_mask(0x4ull);
    uint64_t m07 = plat_horizon_host_mask(0x7ull);
    g_host_mask_07 = m07;

    // Each single Horizon core maps to strictly 1 valid host LP inside proc affinity mask.
    assert(__builtin_popcountll(m0) == 1 && (m0 & (uint64_t)proc) == m0);
    assert(__builtin_popcountll(m1) == 1 && (m1 & (uint64_t)proc) == m1);
    assert(__builtin_popcountll(m2) == 1 && (m2 & (uint64_t)proc) == m2);
    assert((m07 & (uint64_t)proc) == m07);
    if (host_cpus >= 3) {
        assert(m0 != m1 && m1 != m2 && m0 != m2);
        assert(m07 == (m0 | m1 | m2));
    }

    g_expected_lp0 = (uint32_t)__builtin_ctzll(m0);
    g_expected_lp1 = (uint32_t)__builtin_ctzll(m1);

    // 3a. Two mask==0x1 threads (Main prio 44 + AS_Build prio 57) on Core 0.
    g_test_entries[2] = entry_core0_dekker;
    uint32_t h0 = 0, h1 = 0;
    assert(make_guest_thread(2, 0, 1, 44, 0, &h0) == R_OK);
    assert(make_guest_thread(2, 1, 2, 57, 0, &h1) == R_OK);
    assert(start_guest_thread(h0) == R_OK);
    assert(start_guest_thread(h1) == R_OK);

    // Wait for Dekker phase completion and run live migration + priority change on h1.
    while (atomic_load(&g_migrate_stage) != 1) Sleep(1);
    assert(atomic_load(&g_migrate_cpu_before) == g_expected_lp0);
    assert(svc_set_thread_core_mask(h1, 1, 0x2ull) == R_OK);
    assert(svc_set_thread_priority(h1, 30) == R_OK);
    atomic_store(&g_migrate_stage, 2);
    while (atomic_load(&g_migrate_stage) != 3) Sleep(1);
    assert(atomic_load(&g_migrate_cpu_after) == g_expected_lp1);
    assert(atomic_load(&g_migrate_prio_after) == (host_cpus <= 2 ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_HIGHEST));
    assert(svc_set_thread_core_mask(h1, -2, 0) == R_OK);  // Reset back to Core 0 (mask 0x1).
    atomic_store(&g_migrate_stage, 4);
    while (atomic_load(&g_migrate_stage) != 5) Sleep(1);

    join_guest_thread(h0);
    join_guest_thread(h1);

    assert(atomic_load(&g_core0_samples[0]) == 40000 && atomic_load(&g_core0_samples[1]) == 40000);
    assert(atomic_load(&g_core0_bad_cpu) == 0);
    assert(atomic_load(&g_dekker_both_zero) == 0);
    assert(atomic_load(&g_seen_prio[0]) == THREAD_PRIORITY_NORMAL);
    assert(atomic_load(&g_seen_prio[1]) == (host_cpus <= 2 ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_LOWEST));
    assert(atomic_load(&g_migrate_cpu_back) == g_expected_lp0);

    // 3b. Parallel execution across Horizon Core 0 (0x1), Core 1 (0x2), Core 2 (0x4) + multi-core (0x7).
    g_test_entries[3] = entry_core_worker;
    g_test_entries[4] = entry_multicore_worker;
    uint32_t hp[3] = {0}, hm[2] = {0};
    for (int i = 0; i < 3; i++) {
        assert(make_guest_thread(3, (uint64_t)i, 1 + i, 44, i, &hp[i]) == R_OK);
        assert(start_guest_thread(hp[i]) == R_OK);
    }
    assert(make_guest_thread(4, 0, 4, 45, 0, &hm[0]) == R_OK);
    assert(svc_set_thread_core_mask(hm[0], -1, 0x7ull) == R_OK);
    assert(make_guest_thread(4, 1, 5, 59, 0, &hm[1]) == R_OK);
    assert(svc_set_thread_core_mask(hm[1], -1, 0x7ull) == R_OK);
    assert(start_guest_thread(hm[0]) == R_OK);
    assert(start_guest_thread(hm[1]) == R_OK);

    for (int i = 0; i < 3; i++) join_guest_thread(hp[i]);
    join_guest_thread(hm[0]);
    join_guest_thread(hm[1]);

    assert(atomic_load(&g_par_done) == 3);
    assert(atomic_load(&g_par_cpu[0]) == g_expected_lp0);
    assert(atomic_load(&g_par_cpu[1]) == g_expected_lp1);
    assert(atomic_load(&g_par_cpu[2]) == (uint32_t)__builtin_ctzll(m2));
    assert(atomic_load(&g_multi_bad_mask) == 0);

    // 3c. Same-core priority handoff: Main (44) waits on mutex held by AS_Build (57) on Core 0 -> no starvation.
    g_test_entries[5] = entry_low_prio_holder;
    g_test_entries[6] = entry_high_prio_waiter;
    uint32_t hl = 0, hh = 0;
    assert(make_guest_thread(5, 0, 6, 57, 0, &hl) == R_OK);
    assert(make_guest_thread(6, 0, 7, 44, 0, &hh) == R_OK);
    assert(start_guest_thread(hl) == R_OK);
    assert(start_guest_thread(hh) == R_OK);
    join_guest_thread(hl);
    join_guest_thread(hh);
    assert(g_handoff_mutex == 0);

    // 3d. PLAT_PERF_RENDER excludes Horizon Core 0 LP when >= 4 physical cores are available.
    if (host_cpus >= 4) {
        uint64_t rmask = plat_horizon_render_cpu_set_mask();
        assert(rmask != 0);
        assert((rmask & m0) == 0);  // Must exclude Horizon Core 0 LP!
        assert((rmask & (uint64_t)proc) == rmask);
        // Verify on a real OS thread via plat_thread_perf_core(PLAT_PERF_RENDER) + GetThreadSelectedCpuSets.
        ULONG c0_id = 0, len = 0;
        GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
        uint8_t *buf = len ? malloc(len) : NULL;
        assert(buf && GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf, len, &len, GetCurrentProcess(), 0));
        for (ULONG off = 0; off < len;) {
            SYSTEM_CPU_SET_INFORMATION *i = (SYSTEM_CPU_SET_INFORMATION *)(buf + off);
            if (!i->Size) break;
            if (i->Type == CpuSetInformation && i->CpuSet.Group == 0 && i->CpuSet.LogicalProcessorIndex == g_expected_lp0) {
                c0_id = i->CpuSet.Id;
                break;
            }
            off += i->Size;
        }
        free(buf);
        assert(c0_id != 0);

        plat_thread_perf_core(PLAT_PERF_RENDER);
        ULONG sel[64] = {0}, req = 0;
        assert(GetThreadSelectedCpuSets(GetCurrentThread(), sel, 64, &req));
        assert(req > 0 && req <= 64);
        for (ULONG i = 0; i < req; i++) assert(sel[i] != c0_id);
        // Clear selected CPU sets on test main thread before affinity tests.
        SetThreadSelectedCpuSets(GetCurrentThread(), NULL, 0);
    }

    // 3e. Restricted <= 2 LP process affinity mask: slot fallback + anti-starvation priority compression!
    // Spawn a high-prio Core 0 thread doing a HARD busy-spin (no SwitchToThread) while a low-prio Core 2 thread
    // collapsed onto the SAME host LP sets the release flag -> proves zero multi-second priority starvation.
    if (host_cpus >= 3) {
        DWORD_PTR without_cpu0 = proc & ~(DWORD_PTR)1;
        DWORD_PTR two_lps = 0;
        for (int b = 63; b >= 1 && __builtin_popcountll((unsigned long long)two_lps) < 2; b--)
            if ((without_cpu0 >> b) & 1) two_lps |= ((DWORD_PTR)1 << b);
        if (two_lps && SetProcessAffinityMask(GetCurrentProcess(), two_lps)) {
            uint64_t r0 = plat_horizon_host_mask(0x1ull);
            uint64_t r1 = plat_horizon_host_mask(0x2ull);
            uint64_t r2 = plat_horizon_host_mask(0x4ull);
            uint64_t r07 = plat_horizon_host_mask(0x7ull);
            assert(__builtin_popcountll(r0) == 1 && (r0 & (uint64_t)two_lps) == r0 && (r0 & 1ull) == 0);
            assert(__builtin_popcountll(r1) == 1 && (r1 & (uint64_t)two_lps) == r1 && r1 != r0);
            assert(r2 == r0);  // Core 2 collapses onto Core 0's LP on 2-LP host
            assert(r07 == (uint64_t)two_lps);

            // Verify <= 2 LP priority compression (both prio 28 and prio 57 compress to NORMAL)
            // AND hard busy-spin handshake between collapsed Core 0 & Core 2 completes in < 500 ms.
            extern _Atomic int g_lowlp_go, g_lowlp_done, g_lowlp_prio[2];
            extern void entry_lowlp_spin(Cpu *c);
            g_test_entries[7] = entry_lowlp_spin;
            atomic_store(&g_lowlp_go, 0);
            atomic_store(&g_lowlp_done, 0);
            uint32_t hc0 = 0, hc2 = 0;
            assert(make_guest_thread(7, 0, 1, 28, 0, &hc0) == R_OK);  // Core 0, high prio (28)
            assert(make_guest_thread(7, 1, 2, 57, 2, &hc2) == R_OK);  // Core 2, low prio (57) -> same LP as Core 0!
            uint64_t t0 = plat_now_ns();
            assert(start_guest_thread(hc0) == R_OK);
            assert(start_guest_thread(hc2) == R_OK);
            join_guest_thread(hc0);
            join_guest_thread(hc2);
            uint64_t elapsed_ms = (plat_now_ns() - t0) / 1000000ull;
            assert(atomic_load(&g_lowlp_done) == 1);
            assert(atomic_load(&g_lowlp_prio[0]) == THREAD_PRIORITY_NORMAL);
            assert(atomic_load(&g_lowlp_prio[1]) == THREAD_PRIORITY_NORMAL);
            assert(elapsed_ms < 500);

            assert(SetProcessAffinityMask(GetCurrentProcess(), proc));
        }
    }

    printf("PASS: Windows Horizon scheduling (host_cpus=%d, core0->LP%u, core1->LP%u, core2->LP%u, "
           "80000 same-core samples 0 bad-cpu / 0 Dekker-reorder, dynamic migration + prio, 3-core parallel, "
           "render CPU set excludes Core 0, <=2 LP anti-starvation)\n",
           host_cpus, g_expected_lp0, g_expected_lp1, (unsigned)__builtin_ctzll(m2));
}

_Atomic int g_lowlp_go, g_lowlp_done, g_lowlp_prio[2];
void entry_lowlp_spin(Cpu *c) {
    int id = (int)c->x[0];
    atomic_store(&g_lowlp_prio[id], GetThreadPriority(GetCurrentThread()));
    if (id == 0) {
        // Hard CPU busy-spin (no Sleep / no SwitchToThread): would starve a LOWEST/BELOW_NORMAL thread for 3-4s!
        atomic_store_explicit(&g_lowlp_go, 1, memory_order_release);
        uint64_t t0 = plat_now_ns();
        while (!atomic_load_explicit(&g_lowlp_done, memory_order_acquire)) {
            if (plat_now_ns() - t0 > 2000000000ull) abort();
        }
    } else {
        while (!atomic_load_explicit(&g_lowlp_go, memory_order_acquire)) {}
        atomic_store_explicit(&g_lowlp_done, 1, memory_order_release);
    }
}
#endif

int main(int argc, char **argv) {
    // Initialize dummy TLS space for thread_new() (TLS_BASE must be backed in standalone test).
    static uint8_t fake_tls[0x20000];
    tls_next = (uint64_t)(uintptr_t)fake_tls;

#ifdef _WIN32
    if (argc > 1 && strcmp(argv[1], "--check-pcore-off") == 0) {
        // Must be launched with LARECOMP_PCORE=0: verify render CPU sets and priority power-throttling respect it.
        assert(plat_horizon_render_cpu_set_mask() == 0);
        plat_thread_set_priority(0, 44);
        assert(GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_NORMAL);
        puts("PASS: Windows LARECOMP_PCORE=0 respected by render CPU sets and plat_thread_set_priority");
        return 0;
    }
#else
    (void)argc;
    (void)argv;
#endif

    test_npdm_core_mask();
    test_svc_core_mask_validation();
#ifdef _WIN32
    test_windows_affinity_and_priority();
#else
    puts("PASS: NPDM AllowedCpuIdBitmask + Horizon svcSetThreadCoreMask / priority validation");
#endif
    return 0;
}
