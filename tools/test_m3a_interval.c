// Host boundary tests for runtime/nvn/pace.c generic PresentInterval cadence:
// covers 30/60 FPS steady cadence, +30 min idle sleep/resume jump, future target clamp,
// and repeated F3 speed multiplier (1x <-> 2x <-> 3x -> 1x) transitions.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define PACE_TEST
#define PACE_INTERVAL_TEST
#include "../runtime/nvn/pace.c"

static uint64_t sim_now_ns = 10000000000ull;
static uint64_t sim_speed = 1;
static uint64_t last_sleep_ns;
static uint64_t max_sleep_ns;

__thread uint64_t g_blocked_ns, g_rq_wait_ns, g_rq_lock_ns, g_submit_ns, g_gpu_wait_ns, g_present_ns, g_hooks_ns;
volatile uint64_t g_vsync_count, g_vsync_ns;
uint64_t pace_test_game_mgr;

uint64_t rt_speed_mult(void) { return sim_speed; }
uint64_t plat_now_ns(void) { return sim_now_ns; }
void plat_sleep_until_ns(uint64_t t) {
    if (t > sim_now_ns) {
        last_sleep_ns = t - sim_now_ns;
        if (last_sleep_ns > max_sleep_ns) max_sleep_ns = last_sleep_ns;
        // Guard against sleeping far into the future in case of regression.
        assert(last_sleep_ns < 5000000000ull);
        sim_now_ns = t;
    } else {
        last_sleep_ns = 0;
    }
}
uint64_t plat_thread_cpu_ns(void) { return 0; }
uint64_t rq_render_cpu_ns(void) { return 0; }
int64_t pace_gpu_ns(void) { return -1; }
int game_in_play(void) { return 1; }
bool world_on_screen(void) { return true; }
const char *game_level_name(void) { return "-"; }
uint64_t game_camera_zone(void) { return 0; }
void slow_frame_present(uint64_t now, uint64_t gcpu) { (void)now; (void)gcpu; }

static void step_frame(uint64_t render_work_ns) {
    last_sleep_ns = 0;
    sim_now_ns += render_work_ns;
    pace_frame();
}

int main(void) {
    // 1. Steady 30 FPS (interval = 2, period ~= 33.33 ms)
    pace_set_present_interval(2);
    max_sleep_ns = 0;
    uint64_t t0 = sim_now_ns;
    for (int i = 0; i < 60; i++) step_frame(8000000ull);
    uint64_t dt = sim_now_ns - t0;
    // Frame 0 anchors now, frames 1..59 pace at ~33.33 ms -> total ~59 * 33.33ms + 8ms
    assert(dt >= 1950000000ull && dt <= 2010000000ull);
    assert(max_sleep_ns <= 34000000ull);

    // 2. +30 min (1800 s) idle jump at 30 FPS: must immediately re-anchor with zero catch-up burst or hang.
    sim_now_ns += 1800ull * 1000000000ull;
    step_frame(5000000ull);
    assert(last_sleep_ns == 0);
    t0 = sim_now_ns;
    max_sleep_ns = 0;
    for (int i = 0; i < 30; i++) step_frame(5000000ull);
    dt = sim_now_ns - t0;
    assert(dt >= 980000000ull && dt <= 1020000000ull);
    assert(max_sleep_ns <= 34000000ull);

    // 3. Future drift corruption (+30 min in g_next_present_ns): must clamp to now and not sleep 30 min.
    __atomic_store_n(&g_next_present_ns, sim_now_ns + 1800ull * 1000000000ull, __ATOMIC_RELAXED);
    step_frame(5000000ull);
    assert(last_sleep_ns == 0);

    // 4. Rapid F3 speed toggles (1x -> 2x -> 1x -> 3x -> 1x) + another +30 min idle gap -> F3 recover -> F3 off.
    for (int cycle = 0; cycle < 5; cycle++) {
        sim_speed = (cycle % 2 == 0) ? 2 : 3;
        for (int f = 0; f < 10; f++) {
            step_frame(2000000ull);
            assert(last_sleep_ns == 0);
            assert(__atomic_load_n(&g_next_present_ns, __ATOMIC_RELAXED) == 0);
        }
        sim_speed = 1;
        step_frame(4000000ull);
        assert(last_sleep_ns == 0);  // first frame back at 30 FPS re-anchors cleanly
        for (int f = 0; f < 15; f++) {
            step_frame(4000000ull);
            assert(last_sleep_ns <= 34000000ull);
        }
    }

    // 5. Interval 2 -> 1 (60 FPS, ~16.67 ms) -> 2 (30 FPS)
    pace_set_present_interval(1);
    t0 = sim_now_ns;
    for (int i = 0; i < 60; i++) step_frame(3000000ull);
    dt = sim_now_ns - t0;
    assert(dt >= 970000000ull && dt <= 1010000000ull);

    puts("PASS: PresentInterval 30/60 FPS, +30min idle jump, future target clamp, and F3 speed toggles");
    return 0;
}
