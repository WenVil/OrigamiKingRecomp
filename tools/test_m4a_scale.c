// Host boundary test for M4-A fine resolution presets (1x, 1.2x, 1.5x, 2x, match):
// verifies settings.c round-trip parsing/saving and output_scale.c scaling factors.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/settings.h"
#include "../runtime/nvn/output_scale.h"

bool game_is_zelda(void) { return false; }
void bind_preset_pad_nintendo(void) {}
void bind_preset_pad_xbox(void) {}
bool bind_settings_load(const char *k, const char *v) { (void)k; (void)v; return false; }
void bind_settings_save(FILE *f) { (void)f; }
void pace_hitch(const char *why) { (void)why; }
void pace_settings_changed(const char *what) { (void)what; }

static bool near(double a, double b) { return fabs(a - b) < 1e-6; }

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *ini_path = argv[1];
#ifdef _WIN32
    _putenv_s("LARECOMP_SETTINGS", ini_path);
#else
    setenv("LARECOMP_SETTINGS", ini_path, 1);
#endif

    // 1. Verify loading "1.2x" persists cleanly as RES_1_2X -> "resolution = 1.2x"
    FILE *f = fopen(ini_path, "w");
    assert(f);
    fputs("resolution = 1.2x\naspect_mode = 16:9\n", f);
    fclose(f);
    settings_load();
    settings_resolve_defaults(false);
    assert(!g_settings.res_auto && g_settings.res_mode == RES_1_2X);
    settings_save();

    f = fopen(ini_path, "r");
    assert(f);
    char buf[4096] = {0};
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = 0;
    fclose(f);
    assert(strstr(buf, "resolution = 1.2x\n") != NULL);

    // 2. Verify output_scale() exact multipliers for Origami King (1600x900 3D / 1920x1080 UI):
    OutScale os;
    g_settings.res_mode = 1;
    output_scale(1920, 1080, false, 1.0, -1, -1, &os);
    assert(near(os.sx, 1.0) && near(os.sy, 1.0));
    assert(lround(1600.0 * os.sx) == 1600 && lround(900.0 * os.sy) == 900);

    g_settings.res_mode = RES_1_2X;
    output_scale(3840, 2160, false, 2.0, -1, -1, &os);
    assert(near(os.sx, 1.2) && near(os.sy, 1.2) && near(os.ax, 1.2));
    assert(lround(1600.0 * os.sx) == 1920 && lround(900.0 * os.sy) == 1080);
    assert(lround(1920.0 * os.sx) == 2304 && lround(1080.0 * os.sy) == 1296);

    g_settings.res_mode = RES_1_5X;
    output_scale(3840, 2160, false, 3.0, -1, -1, &os);
    assert(near(os.sx, 1.5) && near(os.sy, 1.5));
    assert(lround(1600.0 * os.sx) == 2400 && lround(900.0 * os.sy) == 1350);

    g_settings.res_mode = 2;
    output_scale(3840, 2160, false, 4.0, -1, -1, &os);
    assert(near(os.sx, 2.0) && near(os.sy, 2.0));
    assert(lround(1600.0 * os.sx) == 3200 && lround(900.0 * os.sy) == 1800);

    g_settings.res_mode = RES_MATCH;
    output_scale(1280, 720, false, 5.0, -1, -1, &os);
    assert(near(os.sx, 720.0 / 1080.0));
    output_scale(2560, 1440, false, 6.0, -1, -1, &os);
    assert(near(os.sx, 1440.0 / 1080.0));

    puts("PASS: M4-A fine resolution presets (1x/1.2x/1.5x/2x/match) settings round-trip and output_scale bounds");
    return 0;
}
