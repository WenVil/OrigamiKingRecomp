// Host boundary test for M4-B Origami King v1.0.1 live 30/60 FPS hot-toggle, .webm auto-fallback, and guards.
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/game_addresses.h"
#include "../runtime/hle.h"
#include "../runtime/nvn/pace.h"
#include "../runtime/settings.h"

// Test stubs for runtime dependencies not compiled here
FILE *plat_fopen(const char *p, const char *m) { return fopen(p, m); }
bool plat_is_dir(const char *p) { (void)p; return false; }
bool plat_path_exists(const char *p) { (void)p; return false; }
typedef struct PlatDir PlatDir;
PlatDir *plat_opendir(const char *p) { (void)p; return NULL; }
bool plat_readdir(PlatDir *d, char *n, size_t s, bool *id, uint64_t *sz) { (void)d; (void)n; (void)s; (void)id; (void)sz; return false; }
void plat_closedir(PlatDir *d) { (void)d; }
bool rt_find_subdir_icase(const char *root, const char *name, char *out, size_t n) { (void)root; (void)name; (void)out; (void)n; return false; }
const char *game_release_label(const char *exefs_dir, char *buf, size_t size) { (void)exefs_dir; (void)buf; (void)size; return "test"; }
void bind_preset_pad_nintendo(void) {}
void bind_preset_pad_xbox(void) {}
bool bind_settings_load(const char *k, const char *v) { (void)k; (void)v; return false; }
void bind_settings_save(FILE *f) { (void)f; }
void pace_hitch(const char *why) { (void)why; }
void pace_settings_changed(const char *what) { (void)what; }

static int g_test_pace_interval = 2;
void pace_set_present_interval(int interval) { g_test_pace_interval = interval; }

static bool g_test_video_playing = false;
bool movie_is_video_playing(void) { return g_test_video_playing; }

void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void rt_fatal_trace(void) { abort(); }

static uint64_t g_test_override_addr;
static HostFn g_test_override_fn;
void hle_override(uint64_t guest_addr, HostFn fn, const char *name) {
    (void)name;
    g_test_override_addr = guest_addr;
    g_test_override_fn = fn;
}

static uint64_t g_mock_render_mgr_slot;
static uint64_t g_mock_frame_ctrl_slot;
static int64_t g_mock_active_ns;
static int g_mock_ch_calls[4];
static int g_mock_real_tick_calls;
static uint64_t g_mock_real_tick_ctrl;

static void mock_real_tick(Cpu *c) {
    g_mock_real_tick_calls++;
    uint64_t ctrl = c->x[0];
    g_mock_real_tick_ctrl = ctrl;
    if (ctrl) *(float *)(uintptr_t)(ctrl + 0x44) = ok_fps_compute_base_step(16666667ll, *(int32_t *)(uintptr_t)(ctrl + 0x100), false);
}

static void mock_ch_update(Cpu *c) {
    uint64_t base = g_mock_frame_ctrl_slot;
    uint64_t off = c->x[0] - base;
    if (off == 0x20) g_mock_ch_calls[0]++;
    else if (off == 0x58) g_mock_ch_calls[1]++;
    else if (off == 0x90) g_mock_ch_calls[2]++;
    else if (off == 0xc8) g_mock_ch_calls[3]++;
}

static GameAddrs g_mock_addrs;

GuestFn dispatch_lookup(uint64_t addr) {
    if (addr == g_mock_addrs.OK_FRAME_CTRL_TICK) return mock_real_tick;
    return NULL;
}

void guest_call(Cpu *c, uint64_t addr) {
    if (addr == g_mock_addrs.OK_OE_ACTIVE_TIME) {
        c->x[0] = (uint64_t)g_mock_active_ns;
    } else if (addr == g_mock_addrs.OK_TIME_TO_TICK) {
        // 1 tick = 1 ns in host mock (ConvertToTimeSpan is identity)
    } else if (addr == g_mock_addrs.OK_TICK_TO_TIMESPAN) {
        // identity
    } else if (addr == g_mock_addrs.OK_FRAME_CTRL_CH_UPDATE) {
        mock_ch_update(c);
    }
}

static bool nearf(float a, float b) { return fabsf(a - b) < 1e-5f; }

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *ini_path = argv[1];
#ifdef _WIN32
    _putenv_s("LARECOMP_SETTINGS", ini_path);
#else
    setenv("LARECOMP_SETTINGS", ini_path, 1);
#endif

    // 1. Verify v_ok_101 GameAddrs table lookup has non-zero registered addresses
    uint8_t ok_bid[20] = {0xE7, 0x43, 0x95, 0xF0, 0x66, 0xFD, 0x8C, 0xCB, 0x51, 0xEC,
                          0x17, 0xB3, 0x9B, 0x3D, 0xA2, 0xC8, 0xCF, 0x52, 0x00, 0x89};
    const GameVersion *gv = game_version_by_build_id(ok_bid);
    assert(gv && !strcmp(gv->key, "v_ok_101"));
    assert(gv->addrs->OK_RENDER_MGR == 0x70017ec3e8ull);
    assert(gv->addrs->OK_FRAME_CTRL == 0x700184a020ull);
    assert(gv->addrs->OK_FRAME_CTRL_TICK == 0x700043ea30ull);
    assert(gv->addrs->OK_FRAME_CTRL_CH_UPDATE == 0x700043e8d0ull);

    // 2. Verify settings round-trip for fps_mode (default 30fps, save/load 60fps -> 30fps)
    FILE *f = fopen(ini_path, "w");
    assert(f);
    fputs("fps_mode = 60fps\n", f);
    fclose(f);
    settings_load();
    assert(g_settings.fps_mode == FPS_60);
    settings_save();
    f = fopen(ini_path, "r");
    assert(f);
    char buf[4096] = {0};
    size_t nr = fread(buf, 1, sizeof buf - 1, f);
    buf[nr] = 0;
    fclose(f);
    assert(strstr(buf, "fps_mode = 60fps\n") != NULL);

    // 3. Verify pre-init / NULL pointer guards (no crash or out-of-bounds writes)
    g_ga = NULL;
    ok_fps_sync_state(false);
    ok_fps_sync_state(true);

    g_mock_addrs = *gv->addrs;
    g_mock_addrs.OK_RENDER_MGR = (uint64_t)(uintptr_t)&g_mock_render_mgr_slot;
    g_mock_addrs.OK_FRAME_CTRL = (uint64_t)(uintptr_t)&g_mock_frame_ctrl_slot;
    g_ga = &g_mock_addrs;

    static uint8_t fake_mgr[0x7200];
    static uint8_t fake_ctrl[0x108];
    // Before ctor writes pointers (slots == 0)
    g_mock_render_mgr_slot = 0;
    g_mock_frame_ctrl_slot = 0;
    ok_fps_sync_state(false);
    ok_fps_install_hooks();
    assert(g_test_override_addr == 0x700043ea30ull && g_test_override_fn != NULL);

    Cpu cpu = {0};
    cpu.x[0] = 0;
    g_test_override_fn(&cpu);
    assert(g_mock_real_tick_calls == 1);

    // Before ctor finishes initializing interval (=0) and max_steps (=0)
    memset(fake_mgr, 0, sizeof fake_mgr);
    memset(fake_ctrl, 0, sizeof fake_ctrl);
    g_mock_render_mgr_slot = (uint64_t)(uintptr_t)fake_mgr;
    g_mock_frame_ctrl_slot = (uint64_t)(uintptr_t)fake_ctrl;
    ok_fps_sync_state(true);
    assert(*(uint32_t *)(fake_mgr + 0x71dc) == 0u);  // untouched!
    cpu.x[0] = g_mock_frame_ctrl_slot;
    g_test_override_fn(&cpu);
    assert(g_mock_real_tick_calls == 2);  // safely fell back before max_steps initialized

    // 4. Post-constructor initialized state: 30 <-> 60 <-> .webm <-> 30 hot-toggle without double-halving
    *(uint32_t *)(fake_mgr + 0x71dc) = 2u;   // stock RenderManager init = 2
    *(float *)(fake_ctrl + 0x2c) = 1.0f;     // Ch0 root_rate = 1.0f
    *(float *)(fake_ctrl + 0x44) = 2.0f;     // base_step = 2.0f
    *(int32_t *)(fake_ctrl + 0x100) = 4;     // cap = 4

    // Boot / first present with FPS_60 -> sets RenderMgr+0x71dc = 1
    g_settings.fps_mode = FPS_60;
    g_test_video_playing = false;
    ok_fps_sync_state(true);
    assert(*(uint32_t *)(fake_mgr + 0x71dc) == 1u);

    // Tick at 16.67 ms (60 FPS): base_step MUST become 1.0f and root_rate MUST stay 1.0f!
    g_mock_active_ns = 100000000ll;
    *(uint64_t *)(fake_ctrl + 0x10) = (uint64_t)(g_mock_active_ns - 16666667ll);
    cpu.x[0] = g_mock_frame_ctrl_slot;
    g_test_override_fn(&cpu);
    assert(nearf(*(float *)(fake_ctrl + 0x44), 1.0f));
    assert(nearf(*(float *)(fake_ctrl + 0x2c), 1.0f));  // NO double-halving!
    assert(g_mock_ch_calls[0] == 1 && g_mock_ch_calls[1] == 1 && g_mock_ch_calls[2] == 1 && g_mock_ch_calls[3] == 1);

    // Frame drop to 33.33 ms (30 FPS): dynamic base_step scales up to 2.0f -> NO slow-motion!
    g_mock_active_ns += 33333333ll;
    cpu.x[0] = g_mock_frame_ctrl_slot;
    g_test_override_fn(&cpu);
    assert(nearf(*(float *)(fake_ctrl + 0x44), 2.0f));
    assert(nearf(*(float *)(fake_ctrl + 0x2c), 1.0f));

    // Severe hitch (300 ms > 14 frames): resets cleanly to min_step = 1.0f in 60 FPS mode
    g_mock_active_ns += 300000000ll;
    cpu.x[0] = g_mock_frame_ctrl_slot;
    g_test_override_fn(&cpu);
    assert(nearf(*(float *)(fake_ctrl + 0x44), 1.0f));

    // 5. .webm playback active -> auto-fallback to 30 FPS (interval=2, Tick runs stock min_step=2, root_rate=1.0f)
    g_test_video_playing = true;
    g_test_pace_interval = 1;
    ok_fps_sync_state(true);
    assert(*(uint32_t *)(fake_mgr + 0x71dc) == 2u);
    assert(g_test_pace_interval == 2);
    int real_before = g_mock_real_tick_calls;
    cpu.x[0] = g_mock_frame_ctrl_slot;
    g_test_override_fn(&cpu);
    assert(g_mock_real_tick_calls == real_before + 1);
    assert(nearf(*(float *)(fake_ctrl + 0x44), 2.0f));
    assert(nearf(*(float *)(fake_ctrl + 0x2c), 1.0f));

    // .webm finishes -> auto-restore 60 FPS (interval=1, min_step=1, root_rate=1.0f)
    g_test_video_playing = false;
    ok_fps_sync_state(true);
    assert(*(uint32_t *)(fake_mgr + 0x71dc) == 1u);
    g_mock_active_ns += 16666667ll;
    *(uint64_t *)(fake_ctrl + 0x10) = (uint64_t)(g_mock_active_ns - 16666667ll);
    cpu.x[0] = g_mock_frame_ctrl_slot;
    g_test_override_fn(&cpu);
    assert(nearf(*(float *)(fake_ctrl + 0x44), 1.0f));

    // 6. Hot-toggle back to 30 FPS -> restores interval=2, pace=2, stock Tick (min_step=2), root_rate=1.0f
    g_settings.fps_mode = FPS_30;
    g_test_pace_interval = 1;
    ok_fps_sync_state(true);
    assert(*(uint32_t *)(fake_mgr + 0x71dc) == 2u);
    assert(g_test_pace_interval == 2);
    real_before = g_mock_real_tick_calls;
    cpu.x[0] = g_mock_frame_ctrl_slot;
    g_test_override_fn(&cpu);
    assert(g_mock_real_tick_calls == real_before + 1);
    assert(g_mock_real_tick_ctrl == g_mock_frame_ctrl_slot);
    assert(nearf(*(float *)(fake_ctrl + 0x44), 2.0f));
    assert(nearf(*(float *)(fake_ctrl + 0x2c), 1.0f));

    puts("PASS: M4-B 60fps pre-init guards, 30<->60 hot-toggle, dynamic [1,4] steps (root_rate=1.0f), and .webm fallback");
    return 0;
}
