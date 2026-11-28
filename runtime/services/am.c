// Applet manager (appletOE), apm, and lm.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../settings.h"

#define AM_NO_MESSAGE MAKE_RESULT(128, 3)
#define AM_NO_DATA MAKE_RESULT(128, 2)

static uint32_t msg_event_r, msg_event_w;
static KEvent *msg_event;
static uint32_t msg_queue[16];
static int msg_count;

static bool preselected_popped;
RT_ON_RESET(am_reset) {  // (reboot: the message queue starts over with FocusStateChanged)
    msg_event = NULL;
    msg_event_r = msg_event_w = 0;
    msg_count = 0;
    preselected_popped = false;
}

static void am_init_once(void) {
    if (msg_event) return;
    msg_event = kernel_create_event_pair(&msg_event_w, &msg_event_r);
    msg_queue[msg_count++] = 15;  // FocusStateChanged
    pthread_mutex_lock(&g_klock);
    kernel_signal(msg_event);
    pthread_mutex_unlock(&g_klock);
}

static uint32_t new_event(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

static uint32_t new_signaled_event(void) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
    return r;
}

#define UNHANDLED(iface) LOG("[am] %s cmd %u (unhandled, ok)\n", iface, req->cmd)

static void common_state_getter(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = msg_event_r; break;  // GetEventHandle
    case 1:  // ReceiveMessage
        pthread_mutex_lock(&g_klock);
        if (msg_count) {
            OUT(uint32_t, 0) = msg_queue[0];
            memmove(msg_queue, msg_queue + 1, --msg_count * sizeof(uint32_t));
            if (!msg_count) msg_event->signaled = false;
            resp_size(resp, 4);
        } else {
            resp->result = AM_NO_MESSAGE;
        }
        pthread_mutex_unlock(&g_klock);
        break;
    case 5: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;   // GetOperationMode: docked
    case 6: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetPerformanceMode: boost
    case 8: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;   // GetBootMode
    case 9: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;   // GetCurrentFocusState: in focus
    case 13: case 61: resp->copy_handles[resp->ncopy++] = new_event(); break;
    case 60: {  // GetDefaultDisplayResolution
        int w = getenv("LARECOMP_DISPLAY_W") ? atoi(getenv("LARECOMP_DISPLAY_W")) : 1920;
        LOG("[am] GetDefaultDisplayResolution -> %dx1080\n", w);
        OUT(int32_t, 0) = w; OUT(int32_t, 4) = 1080; resp_size(resp, 8); break;
    }
    default: UNHANDLED("ICommonStateGetter");
    }
}

static void self_controller(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: LOG("[am] application requested exit\n"); exit(0);
    case 9: resp->copy_handles[resp->ncopy++] = new_signaled_event(); break;  // GetLibraryAppletLaunchableEvent
    case 40: OUT(uint64_t, 0) = 1; resp_size(resp, 8); break;  // CreateManagedDisplayLayer
    case 69: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    default: UNHANDLED("ISelfController");
    }
}

static void window_controller(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1: OUT(uint64_t, 0) = 0x1234; resp_size(resp, 8); break;  // GetAppletResourceUserId
    default: UNHANDLED("IWindowController");
    }
}

static void generic_ok(Service *s, IpcReq *req, IpcResp *resp) {
    LOG("[am] %s cmd %u (ok)\n", s->name, req->cmd);
    resp_size(resp, 0x10);
}

// ------------------------------------------------------------------ IStorage / IStorageAccessor
typedef struct {
    uint8_t *data;
    uint64_t size;
    _Atomic int refs;
} AmStorage;

static void am_storage_close(Service *s) {
    AmStorage *st = s->state;
    if (st && atomic_fetch_sub_explicit(&st->refs, 1, memory_order_acq_rel) == 1) {
        free(st->data);
        free(st);
    }
}

static void storage_accessor(Service *s, IpcReq *req, IpcResp *resp) {
    AmStorage *st = s->state;
    if (!st) return;
    switch (req->cmd) {
    case 0: OUT(int64_t, 0) = (int64_t)st->size; resp_size(resp, 8); break;  // GetSize
    case 10: {  // Write(offset, A)
        int64_t off = IN(int64_t, 0);
        IpcBuf *a = in_buf(req, 0);
        if (!a || !a->addr || off < 0 || (uint64_t)off >= st->size) break;
        uint64_t n = a->size;
        if (n > st->size - (uint64_t)off) n = st->size - (uint64_t)off;
        memcpy(st->data + (uint64_t)off, (const void *)(uintptr_t)a->addr, n);
        break;
    }
    case 11: {  // Read(offset, B)
        int64_t off = IN(int64_t, 0);
        IpcBuf *b = out_buf(req, 0);
        if (!b || !b->addr || off < 0 || (uint64_t)off >= st->size) break;
        uint64_t n = b->size;
        if (n > st->size - (uint64_t)off) n = st->size - (uint64_t)off;
        memcpy((void *)(uintptr_t)b->addr, st->data + (uint64_t)off, n);
        break;
    }
    default: LOG("[am] IStorageAccessor cmd %u (ok)\n", req->cmd);
    }
}

static void am_storage(Service *s, IpcReq *req, IpcResp *resp) {
    if (req->cmd == 0) {
        AmStorage *st = s->state;
        atomic_fetch_add_explicit(&st->refs, 1, memory_order_relaxed);
        Service *acc = service_new("IStorageAccessor", storage_accessor, st);
        acc->on_close = am_storage_close;
        ipc_return_object(resp, acc);
    } else {
        LOG("[am] IStorage cmd %u (ok)\n", req->cmd);
    }
}

static Service *new_am_storage(const void *data, uint64_t size) {
    AmStorage *st = calloc(1, sizeof *st);
    st->data = calloc(1, size ? size : 1);
    st->size = size;
    atomic_init(&st->refs, 1);
    if (data && size) memcpy(st->data, data, size);
    Service *svc = service_new("IStorage", am_storage, st);
    svc->on_close = am_storage_close;
    return svc;
}

extern const uint8_t g_user_id[16];

static void application_functions(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1:  // PopLaunchParameter(kind)
        if (IN(uint32_t, 0) == 2 && !preselected_popped) {  // PreselectedUser
            uint8_t p[0x88] = {0};
            *(uint32_t *)p = 0xC79497CA;
            *(uint32_t *)(p + 4) = 1;
            memcpy(p + 8, g_user_id, 16);
            preselected_popped = true;
            ipc_return_object(resp, new_am_storage(p, sizeof p));
        } else {
            resp->result = AM_NO_DATA;
        }
        break;
    case 20: OUT(uint64_t, 0) = 0; resp_size(resp, 8); break;  // EnsureSaveData
    case 21: {  // GetDesiredLanguage: the game's text language (settings: runtime/settings.c)
        char lang[8] = {0};
        const char *lc = settings_language();
        snprintf(lang, sizeof lang, "%s", lc);
        static char last_am_lang[16];
        if (strcmp(last_am_lang, lc) != 0) {
            snprintf(last_am_lang, sizeof last_am_lang, "%s", lc);
            LOG("[am] GetDesiredLanguage -> %s\n", lc);
        }
        memcpy(resp->data, lang, 8);
        resp_size(resp, 8);
        break;
    }
    case 22: {  // SetTerminateResult
        uint32_t res = IN(uint32_t, 0);
        LOG("[am] IApplicationFunctions::SetTerminateResult(0x%08x)\n", res);
        break;
    }
    case 23: memcpy(resp->data, "1.0.0", 6); resp_size(resp, 0x10); break;
    case 40: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // NotifyRunning
    case 130: case 140: resp->copy_handles[resp->ncopy++] = new_event(); break;
    default: UNHANDLED("IApplicationFunctions");
    }
}

// ------------------------------------------------------------------ ILibraryAppletCreator / Accessor
typedef struct {
    uint32_t applet_id, mode;
    uint32_t state_evt_w, state_evt_r;
    KEvent *state_evt;
    bool state_evt_r_copied;
    bool completed;
    bool popped_out;
} LibraryAppletAcc;

// Build the closed-state return storage expected by Horizon SDK library applet wrappers (PopOutData).
static Service *applet_default_out_storage(uint32_t applet_id) {
    if (applet_id == 0x10) {  // PlayerSelect (Psel): Result(4)+pad(4)+Uid(16)
        uint8_t psel[0x18] = {0};
        memcpy(psel + 8, g_user_id, 16);
        LOG("[am] ILibraryAppletAccessor(Psel) PopOutData -> Uid\n");
        return new_am_storage(psel, sizeof psel);
    }
    static const struct { uint32_t id; const char *name; uint64_t size; } zero_outs[] = {
        {0x0c, "Controller", 0x0c},     // ControllerSupportResultInfo
        {0x13, "Web", 0x2000},          // WebPageReturnValue
        {0x17, "OfflineWeb", 0x1010},   // OfflineHtmlPageReturnValue (exit_reason=0 ExitButton)
    };
    for (unsigned i = 0; i < sizeof zero_outs / sizeof *zero_outs; i++) {
        if (zero_outs[i].id == applet_id) {
            LOG("[am] ILibraryAppletAccessor(%s) PopOutData -> %llu bytes\n",
                zero_outs[i].name, (unsigned long long)zero_outs[i].size);
            return new_am_storage(NULL, zero_outs[i].size);
        }
    }
    return NULL;
}

static void library_applet_accessor_close(Service *s) {
    LibraryAppletAcc *acc = s->state;
    if (acc) {
        // Release host-side handles so repeated applet invocations never exhaust the kernel handle table.
        if (acc->state_evt_w) kernel_close_handle(acc->state_evt_w);
        if (!acc->state_evt_r_copied && acc->state_evt_r) kernel_close_handle(acc->state_evt_r);
        free(acc);
    }
}

static void library_applet_accessor(Service *s, IpcReq *req, IpcResp *resp) {
    LibraryAppletAcc *acc = s->state;
    switch (req->cmd) {
    case 0:  // GetAppletStateChangedEvent
        acc->state_evt_r_copied = true;
        resp->copy_handles[resp->ncopy++] = acc->state_evt_r;
        break;
    case 1:  // IsCompleted
        OUT(uint8_t, 0) = acc->completed ? 1 : 0;
        resp_size(resp, 1);
        break;
    case 10:  // Start
        LOG("[am] ILibraryAppletAccessor(id=0x%x) Start\n", acc->applet_id);
        acc->completed = true;
        pthread_mutex_lock(&g_klock);
        kernel_signal(acc->state_evt);
        pthread_mutex_unlock(&g_klock);
        break;
    case 20:  // RequestExit
    case 25:  // Terminate
    case 150: // RequestForAppletToGetForeground
        break;
    case 30:  // GetResult
        resp->result = 0;
        break;
    case 100: // PushInData
    case 102: // PushInteractiveInData
        break;
    case 101: // PopOutData -> IStorage
        if (!acc->popped_out) {
            Service *out = applet_default_out_storage(acc->applet_id);
            acc->popped_out = true;
            if (out) {
                ipc_return_object(resp, out);
                break;
            }
            LOG("[am] ILibraryAppletAccessor(id=0x%x) PopOutData -> AM_NO_DATA\n", acc->applet_id);
        }
        resp->result = AM_NO_DATA;
        break;
    case 103: // PopInteractiveOutData
        resp->result = AM_NO_DATA;
        break;
    case 105: // GetPopOutDataEvent
    case 106: // GetPopInteractiveOutDataEvent
        acc->state_evt_r_copied = true;
        resp->copy_handles[resp->ncopy++] = acc->state_evt_r;
        break;
    case 110: // NeedsToExitProcess
        OUT(uint8_t, 0) = 0;
        resp_size(resp, 1);
        break;
    case 120: // GetLibraryAppletInfo
        OUT(uint32_t, 0) = acc->applet_id;
        OUT(uint32_t, 4) = acc->mode;
        OUT(uint32_t, 8) = 1;
        resp_size(resp, 0x10);
        break;
    case 160: // GetIndirectLayerConsumerHandle
        OUT(uint64_t, 0) = 0;
        resp_size(resp, 8);
        break;
    default:
        UNHANDLED("ILibraryAppletAccessor");
    }
}

static void library_applet_creator(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: {  // CreateLibraryApplet(AppletId, LibraryAppletMode)
        LibraryAppletAcc *acc = calloc(1, sizeof *acc);
        acc->applet_id = IN(uint32_t, 0);
        acc->mode = IN(uint32_t, 4);
        acc->state_evt = kernel_create_event_pair(&acc->state_evt_w, &acc->state_evt_r);
        LOG("[am] ILibraryAppletCreator::CreateLibraryApplet(id=0x%x, mode=%u)\n",
            acc->applet_id, acc->mode);
        Service *svc = service_new("ILibraryAppletAccessor", library_applet_accessor, acc);
        svc->on_close = library_applet_accessor_close;
        ipc_return_object(resp, svc);
        break;
    }
    case 1:  // TerminateAllLibraryApplets
        break;
    case 2:  // AreAnyLibraryAppletsLeft
        OUT(uint8_t, 0) = 0;
        resp_size(resp, 1);
        break;
    case 10: {  // CreateStorage(size)
        uint64_t size = (uint64_t)IN(int64_t, 0);
        ipc_return_object(resp, new_am_storage(NULL, size ? size : 1));
        break;
    }
    default:
        UNHANDLED("ILibraryAppletCreator");
    }
}

static void application_proxy(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static const struct { int cmd; const char *name; ServiceHandler h; } subs[] = {
        {0, "ICommonStateGetter", common_state_getter},
        {1, "ISelfController", self_controller},
        {2, "IWindowController", window_controller},
        {3, "IAudioController", generic_ok},
        {4, "IDisplayController", generic_ok},
        {10, "IProcessWindingController", generic_ok},
        {11, "ILibraryAppletCreator", library_applet_creator},
        {20, "IApplicationFunctions", application_functions},
        {1000, "IDebugFunctions", generic_ok},
    };
    for (unsigned i = 0; i < sizeof subs / sizeof *subs; i++) {
        if (subs[i].cmd == (int)req->cmd) {
            ipc_return_object(resp, service_new(subs[i].name, subs[i].h, NULL));
            return;
        }
    }
    UNHANDLED("IApplicationProxy");
}

SERVICE("appletOE", applet_oe) {
    (void)s;
    am_init_once();
    if (req->cmd == 0) ipc_return_object(resp, service_new("IApplicationProxy", application_proxy, NULL));
    else UNHANDLED("appletOE");
}

// ------------------------------------------------------------------ apm
static void apm_session(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 1) { OUT(uint32_t, 0) = 0x92220008; resp_size(resp, 4); }  // GetPerformanceConfiguration
}

SERVICE("apm", apm) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("apm:ISession", apm_session, NULL));
    else if (req->cmd == 1) { OUT(uint32_t, 0) = 1; resp_size(resp, 4); }
}

// ------------------------------------------------------------------ lm (guest log output)
static void lm_logger(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s; (void)resp;
    if (req->cmd != 0) return;
    IpcBuf *b = in_buf(req, 0);
    if (!b || !b->size) return;
    // Log packets are TLV chunks after a 0x18-byte header; print the string chunks.
    const uint8_t *p = (const uint8_t *)(uintptr_t)b->addr, *end = p + b->size;
    p += 0x18;
    char line[1024];
    int n = 0;
    while (p + 2 <= end) {
        uint8_t key = p[0], len = p[1];
        p += 2;
        if (p + len > end) break;
        if (key == 2 || key == 4 || key == 5 || key == 6 || key == 7) {  // message, file, function, module, thread
            n += snprintf(line + n, sizeof line - n, "%s%.*s", n ? " | " : "", len, (const char *)p);
            if (n >= (int)sizeof line) break;
        }
        p += len;
    }
    if (n) LOG("[lm] %s\n", line);
}

SERVICE("lm", lm) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("lm:ILogger", lm_logger, NULL));
}
