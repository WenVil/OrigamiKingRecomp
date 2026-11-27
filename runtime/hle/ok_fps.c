// Origami King v1.0.1 (E74395F066FD8CCB) live 30 / 60 FPS hot-toggle and .webm video auto-fallback.
//
// ExeFS/main reverse-engineering guarantees:
// - FrameController::Tick (OK_FRAME_CTRL_TICK) has 0 direct BL calls and is invoked exclusively via sead::IDelegate
//   indirect BLR -> rt_dispatch, so hle_override intercepts every frame cleanly without rebuilding lasgame DLL.
// - Relaxing Tick's lower step clamp from [2, 4] to [1, 4] keeps Ch0 root_rate (+0x2c) at 1.0f at all times
//   (no double-halving, true dynamic step pacing without slow motion on frame drops).
// - RenderManager (+0x71dc) and FrameController (OK_FRAME_CTRL) are both secondary guest pointers, checked for
//   non-null and post-constructor field invariants before any read/write.
#include <stdbool.h>
#include <stdint.h>

#include "../game_addresses.h"
#include "../hle.h"
#include "../nvn/pace.h"
#include "../settings.h"

#define OK_RM_INTERVAL_OFF    0x71dcu
#define OK_FC_DELTA_TICK_OFF  0x08u
#define OK_FC_LAST_TICK_OFF   0x10u
#define OK_FC_TOTAL_TICK_OFF  0x18u
#define OK_FC_CH0_OFF         0x20u
#define OK_FC_ROOT_RATE_OFF   0x2cu
#define OK_FC_BASE_STEP_OFF   0x44u
#define OK_FC_CH1_OFF         0x58u
#define OK_FC_CH2_OFF         0x90u
#define OK_FC_CH3_OFF         0xc8u
#define OK_FC_MAX_STEPS_OFF   0x100u

#define OK_TICK_DIV_US        16683.35f  // 1e6 / 59.94 us (0x7000b00b08)
#define OK_TICK_BIAS          0.1f       // 0x7000b00914
#define OK_HITCH_MARGIN       10.0f      // hitch reset threshold = cap + 10.0f

static bool s_seen_present;
static int s_last_mode = -1;  // -1: init, 0: 30 FPS native, 1: 60 FPS active, 2: 30 FPS movie fallback

RT_ON_RESET(ok_fps_reset) {
    __atomic_store_n(&s_seen_present, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_last_mode, -1, __ATOMIC_RELEASE);
}

static uint64_t ok_render_mgr_ptr(void) {
    if (game_is_zelda() || !g_ga || !GA(OK_RENDER_MGR)) return 0;
    uint64_t mgr = *(volatile uint64_t *)(uintptr_t)GA(OK_RENDER_MGR);
    if (!mgr) return 0;
    uint32_t cur = *(volatile uint32_t *)(uintptr_t)(mgr + OK_RM_INTERVAL_OFF);
    if (cur != 1u && cur != 2u) return 0;
    return mgr;
}

static uint64_t ok_frame_ctrl_ptr(void) {
    if (game_is_zelda() || !g_ga || !GA(OK_FRAME_CTRL)) return 0;
    uint64_t ctrl = *(volatile uint64_t *)(uintptr_t)GA(OK_FRAME_CTRL);
    if (!ctrl) return 0;
    int32_t max_steps = *(volatile int32_t *)(uintptr_t)(ctrl + OK_FC_MAX_STEPS_OFF);
    if (max_steps < 1 || max_steps > 16) return 0;
    return ctrl;
}

bool ok_fps_want_60(void) {
    if (game_is_zelda()) return false;
    return g_settings.fps_mode == FPS_60 && !movie_is_video_playing();
}

float ok_fps_compute_base_step(int64_t elapsed_ns, int32_t max_steps, bool use_60) {
    int32_t min_step = use_60 ? 1 : 2;
    int32_t cap = (max_steps >= min_step && max_steps <= 16) ? max_steps : 4;
    int64_t us = elapsed_ns / 1000;
    float raw = ((float)us / OK_TICK_DIV_US) + OK_TICK_BIAS;
    int32_t steps = (int32_t)raw;
    if (steps <= min_step) steps = min_step;
    float s0 = (float)steps;
    float s1 = (float)cap;
    float s2 = s1 + OK_HITCH_MARGIN;
    if (s0 > s2) s0 = (float)min_step;
    else if (s0 > s1) s0 = s1;
    return s0;
}

void ok_fps_sync_state(bool from_present) {
    if (game_is_zelda() || !g_ga || !GA(OK_RENDER_MGR)) return;
    bool video = movie_is_video_playing();
    bool want_60 = (g_settings.fps_mode == FPS_60) && !video;
    int mode = want_60 ? 1 : (g_settings.fps_mode == FPS_60 && video ? 2 : 0);

    int prev_mode = __atomic_load_n(&s_last_mode, __ATOMIC_ACQUIRE);
    if (prev_mode != mode && __atomic_compare_exchange_n(&s_last_mode, &prev_mode, mode, false,
                                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (mode == 1) {
            LOG("[ok-fps] 60 FPS enabled (PresentInterval=1, Tick min_step=1, root_rate=1.0)\n");
        } else if (mode == 2) {
            LOG("[ok-fps] .webm video active: temporarily falling back to 30 FPS (PresentInterval=2)\n");
        } else if (prev_mode >= 1) {
            LOG("[ok-fps] switched back to 30 FPS native (PresentInterval=2, Tick min_step=2)\n");
        }
    }

    if (from_present) {
        __atomic_store_n(&s_seen_present, true, __ATOMIC_RELEASE);
    } else if (!__atomic_load_n(&s_seen_present, __ATOMIC_ACQUIRE)) {
        // Defer touching RenderManager +0x71dc until frame 0 finishes presenting so NVN transitions 1 -> 2 -> 1 cleanly.
        return;
    }

    uint64_t mgr = ok_render_mgr_ptr();
    if (mgr) {
        volatile uint32_t *ivp = (volatile uint32_t *)(uintptr_t)(mgr + OK_RM_INTERVAL_OFF);
        uint32_t want_iv = want_60 ? 1u : 2u;
        if (*ivp != want_iv) *ivp = want_iv;
    }
    if (!want_60 && __atomic_load_n(&s_seen_present, __ATOMIC_ACQUIRE)) {
        pace_set_present_interval(2);
    }
}

static void ok_frame_ctrl_tick(Cpu *c) {
    ok_fps_sync_state(false);

    uint64_t ctrl = c->x[0];
    bool ready = ctrl != 0 && ok_frame_ctrl_ptr() != 0 && GA(OK_OE_ACTIVE_TIME) && GA(OK_TIME_TO_TICK) &&
                 GA(OK_TICK_TO_TIMESPAN) && GA(OK_FRAME_CTRL_CH_UPDATE);

    if (!ok_fps_want_60() || !ready) {
        GuestFn real_tick = g_ga && GA(OK_FRAME_CTRL_TICK) ? dispatch_lookup(GA(OK_FRAME_CTRL_TICK)) : NULL;
        if (real_tick) real_tick(c);
        return;
    }

    guest_call(c, GA(OK_OE_ACTIVE_TIME));
    guest_call(c, GA(OK_TIME_TO_TICK));
    uint64_t now_tick = c->x[0];
    uint64_t prev_tick = *(volatile uint64_t *)(uintptr_t)(ctrl + OK_FC_LAST_TICK_OFF);
    uint64_t total_tick = *(volatile uint64_t *)(uintptr_t)(ctrl + OK_FC_TOTAL_TICK_OFF);
    uint64_t delta = now_tick - prev_tick;
    *(volatile uint64_t *)(uintptr_t)(ctrl + OK_FC_DELTA_TICK_OFF) = delta;
    *(volatile uint64_t *)(uintptr_t)(ctrl + OK_FC_LAST_TICK_OFF) = now_tick;
    *(volatile uint64_t *)(uintptr_t)(ctrl + OK_FC_TOTAL_TICK_OFF) = total_tick + delta;

    c->x[0] = delta;
    guest_call(c, GA(OK_TICK_TO_TIMESPAN));
    int64_t ns = (int64_t)c->x[0];

    int32_t max_steps = *(volatile int32_t *)(uintptr_t)(ctrl + OK_FC_MAX_STEPS_OFF);
    *(volatile float *)(uintptr_t)(ctrl + OK_FC_BASE_STEP_OFF) = ok_fps_compute_base_step(ns, max_steps, true);

    static const uint32_t ch_offs[4] = {OK_FC_CH0_OFF, OK_FC_CH1_OFF, OK_FC_CH2_OFF, OK_FC_CH3_OFF};
    uint64_t ch_fn = GA(OK_FRAME_CTRL_CH_UPDATE);
    for (int i = 0; i < 4; i++) {
        c->x[0] = ctrl + ch_offs[i];
        guest_call(c, ch_fn);
    }
}

void ok_fps_install_hooks(void) {
    static bool installed;
    if (installed || game_is_zelda() || !g_ga || !GA(OK_FRAME_CTRL_TICK)) return;
    installed = true;
    hle_override(GA(OK_FRAME_CTRL_TICK), ok_frame_ctrl_tick, "FrameController::Tick");
}
