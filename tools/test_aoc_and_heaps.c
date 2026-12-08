// Host unit tests for P1 upstream-Zelda contamination cleanup:
// 1. runtime/services/misc.c (aoc:u cmd 5 GetAddOnContentBaseId) returns actual NPDM ProgramId (never Zelda's ID).
// 2. runtime/hle/heaps.c (nn::lmem::CreateUnitHeap) disables 4x host-heap bypass when !game_is_zelda().
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/game_addresses.h"
#include "../runtime/hle.h"
#include "../runtime/ipc.h"

// ---- PE/ELF/Mach-O section sentinels for SERVICE(...) and HLE_FUNC(...)
#ifdef __APPLE__
extern const ServiceDef __start_services[] __asm__("section$start$__DATA$__services");
extern const ServiceDef __stop_services[] __asm__("section$end$__DATA$__services");
extern const HleImplEntry __start_hle_impls[] __asm__("section$start$__DATA$__hle_impls");
extern const HleImplEntry __stop_hle_impls[] __asm__("section$end$__DATA$__hle_impls");
#elif defined(__linux__)
extern const ServiceDef __start_services[], __stop_services[];
extern const HleImplEntry __start_hle_impls[], __stop_hle_impls[];
#else
__attribute__((section(".svc$a"), used)) static const ServiceDef __start_services[1];
__attribute__((section(".svc$z"), used)) static const ServiceDef __stop_services[1];
__attribute__((section(".hle$a"), used)) static const HleImplEntry __start_hle_impls[1];
__attribute__((section(".hle$z"), used)) static const HleImplEntry __stop_hle_impls[1];
#endif

// ---- Mock runtime / kernel / loader symbols for linking misc.c + heaps.c cleanly
static uint64_t g_mock_program_id;
static bool g_mock_is_zelda;

uint64_t kernel_program_id(void) { return g_mock_program_id; }
bool game_is_zelda(void) { return g_mock_is_zelda; }
KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    if (w) *w = 1;
    if (r) *r = 2;
    return NULL;
}
Service *service_new(const char *name, ServiceHandler h, void *state) {
    (void)name; (void)h; (void)state;
    return NULL;
}
void ipc_return_object(IpcResp *resp, Service *s) { (void)resp; (void)s; }
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void rt_fatal_trace(void) { abort(); }

static uint64_t g_last_create_addr, g_last_create_size, g_last_destroy_head;
static int g_create_calls, g_destroy_calls;
enum { MOCK_CREATE_UNIT_FN = 0x7004100000ull, MOCK_DESTROY_UNIT_FN = 0x7004200000ull };

uint64_t loader_find_symbol(const char *name) {
    if (strcmp(name, "_ZN2nn4lmem14CreateUnitHeapEPvmmiiPNS0_6detail8HeapHeadE") == 0) return MOCK_CREATE_UNIT_FN;
    if (strcmp(name, "_ZN2nn4lmem15DestroyUnitHeapEPNS0_6detail8HeapHeadE") == 0) return MOCK_DESTROY_UNIT_FN;
    return 0;
}

void guest_call(Cpu *c, uint64_t addr) {
    if (addr == MOCK_CREATE_UNIT_FN) {
        g_create_calls++;
        g_last_create_addr = c->x[0];
        g_last_create_size = c->x[1];
        c->x[0] = c->x[5] ? c->x[5] : 0x7100008000ull;  // returned HeapHead*
    } else if (addr == MOCK_DESTROY_UNIT_FN) {
        g_destroy_calls++;
        g_last_destroy_head = c->x[0];
    } else {
        abort();
    }
}

static ServiceHandler find_service(const char *name) {
    for (const ServiceDef *d = __start_services; d < __stop_services; d++) {
        if (d->name && strcmp(d->name, name) == 0) return d->handler;
    }
    fprintf(stderr, "missing SERVICE: %s\n", name);
    abort();
}

static HostFn find_hle(const char *name) {
    for (const HleImplEntry *e = __start_hle_impls; e < __stop_hle_impls; e++) {
        if (e->name && strcmp(e->name, name) == 0) return e->fn;
    }
    fprintf(stderr, "missing HLE_FUNC: %s\n", name);
    abort();
}

static void test_aoc_base_id(void) {
    ServiceHandler aoc = find_service("aoc:u");
    Service svc = {.name = "aoc:u", .handler = aoc};

    // Case 1: No NPDM loaded (ProgramId == 0) -> neutral non-Zelda fallback.
    g_mock_program_id = 0;
    IpcReq req = {.cmd = 5};
    IpcResp resp = {0};
    aoc(&svc, &req, &resp);
    uint64_t id_fallback = 0;
    memcpy(&id_fallback, resp.data, sizeof id_fallback);
    assert(resp.result == 0 && resp.data_size == 8);
    assert(id_fallback != 0x01006BB00C6F1000ull);
    assert(id_fallback == 0x0100000000000000ull);

    // Case 2: Origami King NPDM loaded (ProgramId == 0x0100a3900c3e2000).
    g_mock_program_id = 0x0100a3900c3e2000ull;
    memset(&resp, 0, sizeof resp);
    aoc(&svc, &req, &resp);
    uint64_t id_ok = 0;
    memcpy(&id_ok, resp.data, sizeof id_ok);
    assert(resp.result == 0 && resp.data_size == 8);
    assert(id_ok == 0x0100a3900c3e2000ull);

    printf("PASS: test_aoc_base_id (no-NPDM fallback=0x%016llx, Origami King=0x%016llx)\n",
           (unsigned long long)id_fallback, (unsigned long long)id_ok);
}

static void test_heaps_zelda_guard(void) {
    HostFn create_u = find_hle("_ZN2nn4lmem14CreateUnitHeapEPvmmiiPNS0_6detail8HeapHeadE");
    HostFn destroy_u = find_hle("_ZN2nn4lmem15DestroyUnitHeapEPNS0_6detail8HeapHeadE");

    // Case 1: Origami King (!game_is_zelda()): CreateUnitHeap MUST pass guest addr/size untouched (1x, inside guest space).
    g_mock_is_zelda = false;
    g_create_calls = g_destroy_calls = 0;
    uint64_t guest_buf = 0x7100100000ull;
    uint64_t guest_sz = 0x4000ull;
    uint64_t guest_head = 0x7100104000ull;
    Cpu c = {0};
    c.x[0] = guest_buf;
    c.x[1] = guest_sz;
    c.x[2] = 0x80;
    c.x[3] = 0x10;
    c.x[5] = guest_head;
    create_u(&c);
    assert(g_create_calls == 1);
    assert(g_last_create_addr == guest_buf);
    assert(g_last_create_size == guest_sz);
    assert(c.x[0] == guest_head);

    c.x[0] = guest_head;
    destroy_u(&c);
    assert(g_destroy_calls == 1 && g_last_destroy_head == guest_head);

    // Case 2: Zelda (game_is_zelda()): legacy 4x host-heap scaling remains active and frees on DestroyUnitHeap.
    g_mock_is_zelda = true;
    memset(&c, 0, sizeof c);
    c.x[0] = guest_buf;
    c.x[1] = guest_sz;
    c.x[2] = 0x80;
    c.x[3] = 0x10;
    c.x[5] = guest_head;
    create_u(&c);
    assert(g_create_calls == 2);
    assert(g_last_create_addr != guest_buf);
    assert(g_last_create_size == guest_sz * 4ull);
    c.x[0] = guest_head;
    destroy_u(&c);
    assert(g_destroy_calls == 2);

    puts("PASS: test_heaps_zelda_guard (non-Zelda preserves 1x guest buffer; Zelda keeps 4x scaling)");
}

int main(void) {
    test_aoc_base_id();
    test_heaps_zelda_guard();
    return 0;
}
