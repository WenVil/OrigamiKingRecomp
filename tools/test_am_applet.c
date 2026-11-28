// Host regression test for runtime/services/am.c LibraryApplet lifecycle (including OfflineWeb 0x17 on Minus key),
// IStorage refcounting/bounds checks, and kernel handle reclamation.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/hle.h"
#include "../runtime/ipc.h"

// Track active kernel handles and heap allocations to detect leaks across repeated applet cycles.
static int g_active_handles = 0;
static bool g_handle_in_use[65536];
static KEvent g_fake_events[65536];
static uint32_t g_next_handle = 1;

pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
const uint8_t g_user_id[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
const char *settings_language(void) { return "zh-Hans"; }
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void rt_fatal_trace(void) { abort(); }

Service *service_new(const char *name, ServiceHandler h, void *state) {
    Service *s = calloc(1, sizeof *s);
    s->name = name;
    s->handler = h;
    s->state = state;
    s->refs = 1;
    return s;
}
void ipc_return_object(IpcResp *resp, Service *s) { resp->objects[resp->nobjects++] = s; }

KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    uint32_t hw = g_next_handle++;
    uint32_t hr = g_next_handle++;
    assert(hw < 65536 && hr < 65536);
    memset(&g_fake_events[hw], 0, sizeof g_fake_events[hw]);
    g_handle_in_use[hw] = true;
    g_handle_in_use[hr] = true;
    g_active_handles += 2;
    *w = hw;
    *r = hr;
    return &g_fake_events[hw];
}

void kernel_signal(KObject *o) { o->signaled = true; }

void kernel_close_handle(uint32_t h) {
    if (!h || h >= 65536) return;
    if (g_handle_in_use[h]) {
        g_handle_in_use[h] = false;
        g_active_handles--;
    }
}

static void svc_close(Service *s) {
    if (!s) return;
    if (--s->refs == 0) {
        if (s->on_close) s->on_close(s);
        free(s);
    }
}

#undef SERVICE
#define SERVICE(sname, fn) static void fn(Service *s, IpcReq *req, IpcResp *resp)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/services/am.c"

static void call_cmd(Service *s, uint32_t cmd, const void *in_data, uint32_t in_sz, IpcResp *resp) {
    memset(resp, 0, sizeof *resp);
    IpcReq req = {.type = 4, .cmd = cmd, .data = (const uint8_t *)in_data, .data_size = in_sz};
    s->handler(s, &req, resp);
}

static void verify_pop_out_storage(Service *creator, uint32_t applet_id, uint64_t expected_size, bool test_uid) {
    uint32_t args[2] = {applet_id, 0};
    IpcResp resp;
    call_cmd(creator, 0, args, sizeof args, &resp);  // CreateLibraryApplet
    assert(resp.result == 0 && resp.nobjects == 1);
    Service *acc = resp.objects[0];
    LibraryAppletAcc *acc_state = (LibraryAppletAcc *)acc->state;

    call_cmd(acc, 0, NULL, 0, &resp);  // GetAppletStateChangedEvent
    assert(resp.result == 0 && resp.ncopy == 1);
    uint32_t guest_evt_r = resp.copy_handles[0];
    assert(!acc_state->state_evt->signaled);

    call_cmd(acc, 1, NULL, 0, &resp);  // IsCompleted == 0 before Start
    assert(resp.result == 0 && resp.data[0] == 0);

    call_cmd(acc, 10, NULL, 0, &resp);  // Start
    assert(resp.result == 0);
    assert(acc_state->state_evt->signaled);

    call_cmd(acc, 1, NULL, 0, &resp);  // IsCompleted == 1 after Start
    assert(resp.result == 0 && resp.data[0] == 1);

    call_cmd(acc, 30, NULL, 0, &resp);  // GetResult
    assert(resp.result == 0);

    call_cmd(acc, 101, NULL, 0, &resp);  // PopOutData
    assert(resp.result == 0 && resp.nobjects == 1);
    Service *st_svc = resp.objects[0];
    AmStorage *st_ptr = (AmStorage *)st_svc->state;
    assert(atomic_load(&st_ptr->refs) == 1);

    // Open IStorageAccessor
    call_cmd(st_svc, 0, NULL, 0, &resp);
    assert(resp.result == 0 && resp.nobjects == 1);
    Service *st_acc = resp.objects[0];
    assert(atomic_load(&st_ptr->refs) == 2);

    // Close parent IStorage before IStorageAccessor to verify refcounted lifetime.
    svc_close(st_svc);
    assert(atomic_load(&st_ptr->refs) == 1);

    call_cmd(st_acc, 0, NULL, 0, &resp);  // GetSize
    assert(resp.result == 0 && resp.data_size == 8);
    int64_t got_sz = 0;
    memcpy(&got_sz, resp.data, 8);
    assert((uint64_t)got_sz == expected_size);

    uint8_t *buf = malloc((size_t)expected_size);
    assert(buf);
    memset(buf, 0xAA, (size_t)expected_size);
    int64_t off = 0;
    memset(&resp, 0, sizeof resp);
    IpcReq rreq = {.type = 4, .cmd = 11, .data = (const uint8_t *)&off, .data_size = 8, .nb = 1};
    rreq.b[0].addr = (uint64_t)(uintptr_t)buf;
    rreq.b[0].size = expected_size;
    st_acc->handler(st_acc, &rreq, &resp);
    assert(resp.result == 0);
    if (test_uid) {
        assert(memcmp(buf + 8, g_user_id, 16) == 0);
    } else {
        for (uint64_t i = 0; i < expected_size; i++) assert(buf[i] == 0);
    }

    // Out-of-bounds / negative Read & Write safety
    uint8_t tail_probe[64];
    memset(tail_probe, 0x5A, sizeof tail_probe);
    int64_t bad_offs[3] = {-1, (int64_t)expected_size, (int64_t)(expected_size + 4096)};
    for (int i = 0; i < 3; i++) {
        IpcReq bad = {.type = 4, .cmd = 11, .data = (const uint8_t *)&bad_offs[i], .data_size = 8, .nb = 1};
        bad.b[0].addr = (uint64_t)(uintptr_t)tail_probe;
        bad.b[0].size = sizeof tail_probe;
        st_acc->handler(st_acc, &bad, &resp);
        for (size_t k = 0; k < sizeof tail_probe; k++) assert(tail_probe[k] == 0x5A);
    }
    free(buf);

    svc_close(st_acc);  // Releases last ref on AmStorage (frees data + struct cleanly).

    // Second PopOutData must return AM_NO_DATA
    call_cmd(acc, 101, NULL, 0, &resp);
    assert(resp.result == AM_NO_DATA && resp.nobjects == 0);

    svc_close(acc);
    kernel_close_handle(guest_evt_r);
}

int main(void) {
    IpcResp resp = {0};
    Service *oe = calloc(1, sizeof *oe);
    oe->name = "appletOE";
    oe->handler = applet_oe;
    oe->refs = 1;
    call_cmd(oe, 0, NULL, 0, &resp);
    assert(resp.result == 0 && resp.nobjects == 1);
    Service *proxy = resp.objects[0];
    kernel_close_handle(msg_event_w);
    kernel_close_handle(msg_event_r);

    call_cmd(proxy, 11, NULL, 0, &resp);  // GetLibraryAppletCreator
    assert(resp.result == 0 && resp.nobjects == 1);
    Service *creator = resp.objects[0];

    call_cmd(proxy, 20, NULL, 0, &resp);  // GetApplicationFunctions
    assert(resp.result == 0 && resp.nobjects == 1);
    Service *app_fn = resp.objects[0];
    uint32_t term_res = 0x12345678u;
    call_cmd(app_fn, 22, &term_res, sizeof term_res, &resp);  // SetTerminateResult
    assert(resp.result == 0);

    // 1. Verify OfflineWeb (0x17 - Minus key), Web (0x13), Controller (0x0C), and PlayerSelect (0x10)
    verify_pop_out_storage(creator, 0x17, 0x1010, false);
    verify_pop_out_storage(creator, 0x13, 0x2000, false);
    verify_pop_out_storage(creator, 0x0c, 0x0c, false);
    verify_pop_out_storage(creator, 0x10, 0x18, true);

    // 2. Verify unknown applet returns AM_NO_DATA cleanly
    uint32_t unk_args[2] = {0x99, 0};
    call_cmd(creator, 0, unk_args, sizeof unk_args, &resp);
    Service *unk_acc = resp.objects[0];
    call_cmd(unk_acc, 10, NULL, 0, &resp);
    call_cmd(unk_acc, 101, NULL, 0, &resp);
    assert(resp.result == AM_NO_DATA && resp.nobjects == 0);
    svc_close(unk_acc);  // state_evt_r was never copied, so BOTH w and r handles must be closed!
    assert(g_active_handles == 0);

    // 3. Stress test 5,000 OfflineWeb (0x17) open/start/pop/close cycles (> MAX_HANDLES 4096)
    for (int i = 0; i < 5000; i++) {
        uint32_t a[2] = {0x17, 0};
        call_cmd(creator, 0, a, sizeof a, &resp);
        Service *acc = resp.objects[0];
        int64_t create_sz = 0x2000;
        call_cmd(creator, 10, &create_sz, 8, &resp);
        Service *in_st = resp.objects[0];
        svc_close(in_st);
        call_cmd(acc, 10, NULL, 0, &resp);
        call_cmd(acc, 101, NULL, 0, &resp);
        assert(resp.result == 0 && resp.nobjects == 1);
        svc_close(resp.objects[0]);
        svc_close(acc);
    }
    assert(g_active_handles == 0);

    svc_close(app_fn);
    svc_close(creator);
    svc_close(proxy);
    free(oe);
    puts("PASS: AM LibraryApplet (OfflineWeb 0x17 / Web 0x13 / Controller 0x0c / Psel 0x10), IStorage refcount/bounds, and handle cleanup");
    return 0;
}
