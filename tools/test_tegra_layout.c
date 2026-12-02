// Host regression test for NVNpackagedTextureLayout 3D bh/bd parsing, Tegra block-linear storage
// sizing/deswizzling (including multi-level 3D mip reduction), and real .probe.bntx.zst validation.
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#include "../runtime/hle.h"
#include "../runtime/nvn/nvn.h"
#include "../runtime/nvn/pace.h"
#include "../runtime/nvn/renderer.h"
#include "../runtime/nvn/rqueue.h"
#include "../runtime/nvn/shader_prep.h"
#include "../runtime/nvn/tegra.h"

// ---- PE/ELF/Mach-O section sentinels matching runtime/dispatch.c so NVN(...) entries in objects.c are discoverable
#ifdef __APPLE__
extern const HleImplEntry __start_hle_impls[] __asm__("section$start$__DATA$__hle_impls");
extern const HleImplEntry __stop_hle_impls[] __asm__("section$end$__DATA$__hle_impls");
#elif defined(__linux__)
extern const HleImplEntry __start_hle_impls[], __stop_hle_impls[];
#else
__attribute__((section(".hle$a"), used)) static const HleImplEntry __start_hle_impls[1];
__attribute__((section(".hle$z"), used)) static const HleImplEntry __stop_hle_impls[1];
#endif

static HostFn find_hle(const char *name) {
    for (const HleImplEntry *e = __start_hle_impls + 1; e < __stop_hle_impls; e++) {
        if (e->name && strcmp(e->name, name) == 0) return e->fn;
    }
    fprintf(stderr, "missing HLE function: %s\n", name);
    abort();
}

// ---- Minimal runtime stubs for linking runtime/nvn/objects.c standalone
const char *g_romfs_dir = NULL;
uint64_t rq_trace_t0 = 0;

void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void rt_fatal_trace(void) { abort(); }
uint64_t plat_now_ns(void) { return 0; }
void ok_fps_sync_state(bool from_present) { (void)from_present; }
void pace_set_present_interval(int interval) { (void)interval; }
void shader_prep_boot(const char *romfs) { (void)romfs; }

void backend_init(void) {}
void backend_execute(uint64_t handle) { (void)handle; }
void backend_present(NvnTexture *tex) { (void)tex; }
void backend_texture_destroyed(NvnTexture *tex) { (void)tex; }
void backend_texture_view_format(NvnTexture *tex, uint32_t format) { (void)tex; (void)format; }
void backend_pool_written(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

void renderer_flush(void) {}
void renderer_sync(void) {}
uint64_t renderer_fence_seq(void) { return 0; }
void renderer_wait_seq(uint64_t seq) { (void)seq; }
uint64_t renderer_present_count(void) { return 0; }

bool rq_on(void) { return false; }
uint64_t rq_submit(uint64_t handle) { (void)handle; return 0; }
void rq_destroy_texture(NvnTexture *t) { free(t); }
void rq_destroy_desc_pool(NvnDescPool *d, bool is_sampler) { (void)d; (void)is_sampler; }
uint64_t rq_wait_item(uint64_t q) { (void)q; return 0; }
uint64_t rq_fence_seq(void) { return 0; }
bool rq_fence_info(uint64_t q, uint64_t *behind, bool *untranslated) { (void)q; (void)behind; (void)untranslated; return false; }
uint64_t rq_current_item(void) { return 0; }
void rq_drain(void) {}
void rq_flush(void) {}
void rq_watch(const char *what, uint64_t arg) { (void)what; (void)arg; }
void rq_hang_watch_start(void) {}
void rq_fence_times(uint64_t wait_start, uint64_t *translate_ns, uint64_t *head_ns) {
    (void)wait_start;
    if (translate_ns) *translate_ns = 0;
    if (head_ns) *head_ns = 0;
}

// ---- HLE call wrappers for NVN texture/builder entry points
typedef struct {
    HostFn set_defaults;
    HostFn set_target;
    HostFn set_size2d;
    HostFn set_size3d;
    HostFn set_depth;
    HostFn set_levels;
    HostFn set_format;
    HostFn set_packaged_layout;
    HostFn set_storage;
    HostFn get_storage_size;
    HostFn tex_init;
    HostFn tex_finalize;
    HostFn tex_get_storage_size;
} NvnFns;

static NvnFns g_nvn;

static void init_nvn_fns(void) {
    g_nvn.set_defaults = find_hle("nvnTextureBuilderSetDefaults");
    g_nvn.set_target = find_hle("nvnTextureBuilderSetTarget");
    g_nvn.set_size2d = find_hle("nvnTextureBuilderSetSize2D");
    g_nvn.set_size3d = find_hle("nvnTextureBuilderSetSize3D");
    g_nvn.set_depth = find_hle("nvnTextureBuilderSetDepth");
    g_nvn.set_levels = find_hle("nvnTextureBuilderSetLevels");
    g_nvn.set_format = find_hle("nvnTextureBuilderSetFormat");
    g_nvn.set_packaged_layout = find_hle("nvnTextureBuilderSetPackagedTextureLayout");
    g_nvn.set_storage = find_hle("nvnTextureBuilderSetStorage");
    g_nvn.get_storage_size = find_hle("nvnTextureBuilderGetStorageSize");
    g_nvn.tex_init = find_hle("nvnTextureInitialize");
    g_nvn.tex_finalize = find_hle("nvnTextureFinalize");
    g_nvn.tex_get_storage_size = find_hle("nvnTextureGetStorageSize");
}

static uint64_t hle_call3(HostFn fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    Cpu c = {0};
    c.x[0] = a0;
    c.x[1] = a1;
    c.x[2] = a2;
    c.x[3] = a3;
    fn(&c);
    return c.x[0];
}

enum { NVN_TARGET_2D = 1, NVN_TARGET_3D = 2, NVN_TARGET_2D_ARRAY = 4, NVN_TARGET_CUBE = 8 };
enum { NVN_FMT_R16F = 0x05, NVN_FMT_RGBA8 = 0x25, NVN_FMT_R11G11B10F = 0x3F, NVN_FMT_BC3 = 0x48, NVN_FMT_BC7 = 0x4B };

typedef struct {
    uint8_t builder[256];
    uint8_t tex_guest[256];
    NvnPool pool;
    uint64_t pool_guest;
} BuiltTex;

static NvnTexture *build_and_init_tex(BuiltTex *bt, uint32_t target, uint32_t w, uint32_t h, uint32_t d, uint32_t levels,
                                      uint32_t fmt, uint64_t *packaged_layout, uint8_t *texels, uint64_t texels_size,
                                      uint64_t *out_builder_size) {
    memset(bt, 0, sizeof *bt);
    bt->pool.storage = (uint64_t)(uintptr_t)texels;
    bt->pool.size = texels_size ? texels_size : (1ull << 30);
    bt->pool_guest = (uint64_t)(uintptr_t)&bt->pool;

    uint64_t b = (uint64_t)(uintptr_t)bt->builder;
    hle_call3(g_nvn.set_defaults, b, 0, 0, 0);
    hle_call3(g_nvn.set_target, b, target, 0, 0);
    if (target == NVN_TARGET_3D) {
        hle_call3(g_nvn.set_size3d, b, w, h, d);
    } else {
        hle_call3(g_nvn.set_size2d, b, w, h, 0);
        if (d > 1) hle_call3(g_nvn.set_depth, b, d, 0, 0);
    }
    if (levels > 1) hle_call3(g_nvn.set_levels, b, levels, 0, 0);
    hle_call3(g_nvn.set_format, b, fmt, 0, 0);
    if (packaged_layout) hle_call3(g_nvn.set_packaged_layout, b, (uint64_t)(uintptr_t)packaged_layout, 0, 0);
    if (out_builder_size) *out_builder_size = hle_call3(g_nvn.get_storage_size, b, 0, 0, 0);

    hle_call3(g_nvn.set_storage, b, (uint64_t)(uintptr_t)&bt->pool_guest, 0, 0);
    uint64_t ok = hle_call3(g_nvn.tex_init, (uint64_t)(uintptr_t)bt->tex_guest, b, 0, 0);
    assert(ok == 1);
    return HOST(NvnTexture, bt->tex_guest);
}

static void finalize_built_tex(BuiltTex *bt) {
    hle_call3(g_nvn.tex_finalize, (uint64_t)(uintptr_t)bt->tex_guest, 0, 0, 0);
}

static float unpack_f11(uint32_t bits) {
    uint32_t exp = (bits >> 6) & 0x1Fu;
    uint32_t mant = bits & 0x3Fu;
    if (exp == 31) return mant ? NAN : INFINITY;
    if (exp == 0) return ldexpf((float)mant / 64.0f, -14);
    return ldexpf(1.0f + (float)mant / 64.0f, (int)exp - 15);
}

static float unpack_f10(uint32_t bits) {
    uint32_t exp = (bits >> 5) & 0x1Fu;
    uint32_t mant = bits & 0x1Fu;
    if (exp == 31) return mant ? NAN : INFINITY;
    if (exp == 0) return ldexpf((float)mant / 32.0f, -14);
    return ldexpf(1.0f + (float)mant / 32.0f, (int)exp - 15);
}

static float unpack_f16(uint16_t h) {
    uint32_t sign = (h >> 15) & 1u;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    float v;
    if (exp == 31) v = mant ? NAN : INFINITY;
    else if (exp == 0) v = ldexpf((float)mant / 1024.0f, -14);
    else v = ldexpf(1.0f + (float)mant / 1024.0f, (int)exp - 15);
    return sign ? -v : v;
}

static void test_packaged_layout_3d_and_2d(void) {
    BuiltTex bt;
    uint64_t sz = 0;

    // 1. W1G3_Observatory light probe size 48x46x12 R11G11B10F pl=0x40 (must be 0x24000, bh=0, bd=4).
    uint64_t pl40_bntx = 0x0001000700000040ull;
    NvnTexture *t = build_and_init_tex(&bt, NVN_TARGET_3D, 48, 46, 12, 1, NVN_FMT_R11G11B10F, &pl40_bntx, NULL, 0, &sz);
    assert(sz == 0x24000);
    assert(hle_call3(g_nvn.tex_get_storage_size, (uint64_t)(uintptr_t)bt.tex_guest, 0, 0, 0) == 0x24000);
    assert(t->layout.block_height_log2 == 0);
    assert(t->layout.block_depth_log2 == 4);
    finalize_built_tex(&bt);

    // 2. Tall 3D volume (128x128x8) with pl=0x20 / 0x30 / 0x40: bh==0 must override auto bh=4,
    //    and bd=2 / bd=3 must NOT be overwritten/lifted back to bd=4 by tegra_layout_init.
    uint64_t pls_3d[3] = {0x20ull, 0x30ull, 0x40ull};
    for (uint32_t i = 0; i < 3; i++) {
        uint64_t pl = 0x0001000700000000ull | pls_3d[i];
        uint32_t expect_bd = (uint32_t)(pls_3d[i] >> 4);
        t = build_and_init_tex(&bt, NVN_TARGET_3D, 128, 128, 8, 1, NVN_FMT_R11G11B10F, &pl, NULL, 0, &sz);
        assert(t->layout.block_height_log2 == 0);
        assert(t->layout.block_depth_log2 == expect_bd);
        finalize_built_tex(&bt);
    }

    // 3. Explicit pl=0x32 (non-zero bh=2 and bd=3), pl=0 (must keep auto tegra_layout_init defaults),
    //    and active BNTX header pl=0x0001000700000000 (low byte == 0 -> must explicitly force bh=0, bd=0).
    uint64_t pl32 = 0x32ull;
    t = build_and_init_tex(&bt, NVN_TARGET_3D, 64, 64, 16, 1, NVN_FMT_RGBA8, &pl32, NULL, 0, &sz);
    assert(t->layout.block_height_log2 == 2);
    assert(t->layout.block_depth_log2 == 3);
    finalize_built_tex(&bt);

    uint64_t pl_unset = 0ull;
    t = build_and_init_tex(&bt, NVN_TARGET_3D, 128, 128, 8, 1, NVN_FMT_RGBA8, &pl_unset, NULL, 0, &sz);
    assert(t->layout.block_height_log2 == 4);
    assert(t->layout.block_depth_log2 == 3);
    finalize_built_tex(&bt);

    uint64_t pl_bntx_bh0 = 0x0001000700000000ull;  // BNTX header tag with byte 0 == 0x00 -> bh=0, bd=0
    t = build_and_init_tex(&bt, NVN_TARGET_3D, 128, 128, 8, 1, NVN_FMT_RGBA8, &pl_bntx_bh0, NULL, 0, &sz);
    assert(t->layout.block_height_log2 == 0);
    assert(t->layout.block_depth_log2 == 0);
    finalize_built_tex(&bt);

    // 4. Exact ROMFS sizes for pl=0x20 and pl=0x30 probes:
    uint64_t pl20 = 0x20ull, pl30 = 0x30ull;
    t = build_and_init_tex(&bt, NVN_TARGET_3D, 74, 76, 4, 1, NVN_FMT_R11G11B10F, &pl20, NULL, 0, &sz);
    assert(sz == 0x19000 && t->layout.block_height_log2 == 0 && t->layout.block_depth_log2 == 2);
    finalize_built_tex(&bt);

    t = build_and_init_tex(&bt, NVN_TARGET_3D, 11, 8, 9, 1, NVN_FMT_R11G11B10F, &pl30, NULL, 0, &sz);
    assert(sz == 0x2000 && t->layout.block_height_log2 == 0 && t->layout.block_depth_log2 == 3);
    finalize_built_tex(&bt);

    t = build_and_init_tex(&bt, NVN_TARGET_3D, 18, 28, 10, 1, NVN_FMT_R11G11B10F, &pl30, NULL, 0, &sz);
    assert(sz == 0x10000 && t->layout.block_height_log2 == 0 && t->layout.block_depth_log2 == 3);
    finalize_built_tex(&bt);

    // 5. 2D, 2DArray, and Cubemap regression:
    //    - packaged_layout == 0 preserves tegra_layout_init defaults (e.g. 256x144 thumbnail.bntx -> bh=4, bd=0)
    //    - active BNTX pl=0x0001000700000000 + (0..5) sets bh=0..5 and ALWAYS keeps bd=0
    t = build_and_init_tex(&bt, NVN_TARGET_2D, 256, 144, 1, 1, NVN_FMT_RGBA8, &pl_unset, NULL, 0, &sz);
    assert(t->layout.block_height_log2 == 4 && t->layout.block_depth_log2 == 0);
    finalize_built_tex(&bt);

    const uint32_t targets2d[3] = {NVN_TARGET_2D, NVN_TARGET_2D_ARRAY, NVN_TARGET_CUBE};
    const uint32_t depths2d[3] = {1, 4, 6};
    for (uint32_t ti = 0; ti < 3; ti++) {
        for (uint64_t bh = 0; bh <= 5; bh++) {
            uint64_t pl = 0x0001000700000000ull | bh;
            t = build_and_init_tex(&bt, targets2d[ti], 64, 64, depths2d[ti], 1, NVN_FMT_RGBA8, &pl, NULL, 0, &sz);
            assert(t->layout.block_height_log2 == bh);
            assert(t->layout.block_depth_log2 == 0);
            finalize_built_tex(&bt);
        }
    }

    // 6. Beta.5 HUD regression fixtures (Counter_S 40x40 BC3, Timer 32x40 BC3, ResultInfo 64x40 lv=7 BC7):
    //    Driver default for 40px block-compressed height (hb=10) is bh=1, but BNTX packs them with pl=0x0001000700000000 (bh=0).
    t = build_and_init_tex(&bt, NVN_TARGET_2D, 40, 40, 1, 1, NVN_FMT_BC3, NULL, NULL, 0, &sz);
    assert(t->layout.block_height_log2 == 1 && t->layout.block_depth_log2 == 0 && sz == 3072);
    finalize_built_tex(&bt);

    t = build_and_init_tex(&bt, NVN_TARGET_2D, 40, 40, 1, 1, NVN_FMT_BC3, &pl_bntx_bh0, NULL, 0, &sz);
    assert(t->layout.block_height_log2 == 0 && t->layout.block_depth_log2 == 0 && sz == 3072);
    LevelLayout lv_cs = tegra_level(&t->layout, 0);
    assert(lv_cs.wb == 10 && lv_cs.hb == 10 && lv_cs.block_height_log2 == 0 && lv_cs.block_depth_log2 == 0);
    uint8_t cs_lin[10 * 10 * 16], cs_swz[3072], cs_dec_bh0[10 * 10 * 16], cs_dec_bh1[10 * 10 * 16];
    for (size_t i = 0; i < sizeof cs_lin; i++) cs_lin[i] = (uint8_t)((i * 73u + 19u) & 0xFFu);
    memset(cs_swz, 0, sizeof cs_swz);
    tegra_swizzle(cs_lin, cs_swz, 10, 10, 1, 16, 0, 0);
    tegra_deswizzle(cs_swz, cs_dec_bh0, 10, 10, 1, 16, lv_cs.block_height_log2, lv_cs.block_depth_log2);
    tegra_deswizzle(cs_swz, cs_dec_bh1, 10, 10, 1, 16, 1, 0);
    assert(memcmp(cs_lin, cs_dec_bh0, sizeof cs_lin) == 0);
    assert(memcmp(cs_lin, cs_dec_bh1, sizeof cs_lin) != 0);
    finalize_built_tex(&bt);

    t = build_and_init_tex(&bt, NVN_TARGET_2D, 32, 40, 1, 1, NVN_FMT_BC3, &pl_bntx_bh0, NULL, 0, &sz);
    assert(t->layout.block_height_log2 == 0 && t->layout.block_depth_log2 == 0 && sz == 2048);
    finalize_built_tex(&bt);

    t = build_and_init_tex(&bt, NVN_TARGET_2D, 64, 40, 1, 7, NVN_FMT_BC7, &pl_bntx_bh0, NULL, 0, &sz);
    assert(t->layout.block_height_log2 == 0 && t->layout.block_depth_log2 == 0 && sz == 7680);
    finalize_built_tex(&bt);
}

static void test_3d_deswizzle_roundtrip_and_mips(void) {
    struct { uint32_t w, h, d, levels; uint64_t pl; uint32_t exp_bh, exp_bd; } cases[] = {
        {17, 13, 9, 1, 0x20, 0, 2},
        {18, 28, 10, 1, 0x30, 0, 3},
        {48, 46, 12, 4, 0x40, 0, 4},
        {35, 37, 12, 4, 0x32, 2, 3},
    };
    for (size_t ci = 0; ci < sizeof cases / sizeof cases[0]; ci++) {
        const FormatInfo *fi = nvn_format_info(NVN_FMT_R11G11B10F);
        assert(fi && fi->bpb == 4);
        TexLayout t = {
            .width = cases[ci].w, .height = cases[ci].h, .depth = cases[ci].d,
            .layers = 1, .levels = cases[ci].levels, .fmt = fi,
        };
        tegra_layout_init(&t);
        tegra_layout_apply_packaged(&t, cases[ci].pl);
        assert(t.block_height_log2 == cases[ci].exp_bh);
        assert(t.block_depth_log2 == cases[ci].exp_bd);

        uint64_t total = tegra_total_size(&t);
        uint8_t *swz_buf = calloc(1, total);
        assert(swz_buf);

        uint32_t prev_bh = t.block_height_log2, prev_bd = t.block_depth_log2;
        for (uint32_t lv = 0; lv < t.levels; lv++) {
            LevelLayout l = tegra_level(&t, lv);
            assert(l.offset < total);
            assert(l.block_height_log2 <= prev_bh);
            assert(l.block_depth_log2 <= prev_bd);
            prev_bh = l.block_height_log2;
            prev_bd = l.block_depth_log2;

            size_t lin_sz = (size_t)l.wb * l.hb * l.d * 4u;
            uint8_t *src = malloc(lin_sz), *dst = calloc(1, lin_sz);
            assert(src && dst);
            for (uint32_t z = 0; z < l.d; z++) {
                for (uint32_t y = 0; y < l.hb; y++) {
                    for (uint32_t x = 0; x < l.wb; x++) {
                        size_t off = (((size_t)z * l.hb + y) * l.wb + x) * 4u;
                        src[off + 0] = (uint8_t)(x + lv * 3);
                        src[off + 1] = (uint8_t)(y + lv * 7);
                        src[off + 2] = (uint8_t)(z + lv * 11);
                        src[off + 3] = (uint8_t)(0xA5u ^ (x + y + z));
                    }
                }
            }
            tegra_swizzle(src, swz_buf + l.offset, l.wb, l.hb, l.d, 4, l.block_height_log2, l.block_depth_log2);
            tegra_deswizzle(swz_buf + l.offset, dst, l.wb, l.hb, l.d, 4, l.block_height_log2, l.block_depth_log2);
            assert(memcmp(src, dst, lin_sz) == 0);
            free(src);
            free(dst);
        }
        free(swz_buf);
    }
}

static uint16_t rd_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void validate_probe_bntx(const char *romfs_dir, const char *rel_path) {
    char full_path[1024];
    snprintf(full_path, sizeof full_path, "%s/%s", romfs_dir, rel_path);
    FILE *f = fopen(full_path, "rb");
    if (!f) {
        fprintf(stderr, "FAIL: missing probe fixture %s\n", full_path);
        abort();
    }
    fseek(f, 0, SEEK_END);
    long csz_l = ftell(f);
    fseek(f, 0, SEEK_SET);
    assert(csz_l > 0);
    size_t csz = (size_t)csz_l;
    uint8_t *cbuf = malloc(csz);
    assert(cbuf && fread(cbuf, 1, csz, f) == csz);
    fclose(f);

    unsigned long long dsz = ZSTD_getFrameContentSize(cbuf, csz);
    assert(dsz != ZSTD_CONTENTSIZE_ERROR && dsz != ZSTD_CONTENTSIZE_UNKNOWN);
    uint8_t *dbuf = malloc((size_t)dsz);
    assert(dbuf && ZSTD_decompress(dbuf, (size_t)dsz, cbuf, csz) == dsz);
    free(cbuf);

    assert(dsz > 0x40 && memcmp(dbuf, "BNTX", 4) == 0);
    uint32_t cnt = rd_u32(dbuf + 0x24);
    uint64_t ptrs = rd_u64(dbuf + 0x28);
    assert(cnt > 0 && ptrs + (uint64_t)cnt * 8 <= dsz);

    uint32_t checked_3d = 0;
    for (uint32_t ti = 0; ti < cnt; ti++) {
        uint64_t i = rd_u64(dbuf + ptrs + (uint64_t)ti * 8);
        assert(i + 0x78 <= dsz && memcmp(dbuf + i, "BRTI", 4) == 0);

        uint16_t levels = rd_u16(dbuf + i + 0x16);
        uint32_t bntx_fmt = rd_u32(dbuf + i + 0x1C);
        uint32_t w = rd_u32(dbuf + i + 0x24);
        uint32_t h = rd_u32(dbuf + i + 0x28);
        uint32_t d = rd_u32(dbuf + i + 0x2C);
        uint64_t pl = rd_u64(dbuf + i + 0x34);
        uint32_t img_sz = rd_u32(dbuf + i + 0x50);
        uint64_t mip_ptrs_off = rd_u64(dbuf + i + 0x70);
        assert(mip_ptrs_off + 8 <= dsz);
        uint64_t mip0 = rd_u64(dbuf + mip_ptrs_off);
        assert(mip0 + img_sz <= dsz);

        uint32_t nvn_fmt = 0;
        if (bntx_fmt == 0x0F05u) nvn_fmt = NVN_FMT_R11G11B10F;
        else if (bntx_fmt == 0x0A05u) nvn_fmt = NVN_FMT_R16F;
        else {
            fprintf(stderr, "unexpected probe BNTX format %#x in %s\n", bntx_fmt, rel_path);
            abort();
        }

        uint32_t target = d > 1 ? NVN_TARGET_3D : NVN_TARGET_2D;
        BuiltTex bt;
        uint64_t built_sz = 0;
        NvnTexture *t = build_and_init_tex(&bt, target, w, h, d, levels, nvn_fmt, &pl, dbuf + mip0, img_sz, &built_sz);
        assert(built_sz == img_sz);

        if (d > 1) {
            checked_3d++;
            assert(t->layout.block_height_log2 == (uint32_t)(pl & 0xFu));
            assert(t->layout.block_depth_log2 == (uint32_t)((pl >> 4) & 0xFu));
        } else if (pl) {
            assert(t->layout.block_height_log2 == (uint32_t)(pl & 0xFu));
            assert(t->layout.block_depth_log2 == 0);
        }

        LevelLayout l0 = tegra_level(&t->layout, 0);
        uint32_t bpb = nvn_fmt == NVN_FMT_R11G11B10F ? 4u : 2u;
        size_t lin_sz = (size_t)l0.wb * l0.hb * l0.d * bpb;
        uint8_t *lin = malloc(lin_sz);
        assert(lin);
        tegra_deswizzle(dbuf + mip0, lin, l0.wb, l0.hb, l0.d, bpb, l0.block_height_log2, l0.block_depth_log2);

        size_t ntexels = (size_t)l0.wb * l0.hb * l0.d;
        uint32_t nan_cnt = 0, inf_cnt = 0;
        float max_val = 0.0f;
        if (nvn_fmt == NVN_FMT_R11G11B10F) {
            for (size_t k = 0; k < ntexels; k++) {
                uint32_t p = rd_u32(lin + k * 4u);
                float c[3] = {
                    unpack_f11(p & 0x7FFu),
                    unpack_f11((p >> 11) & 0x7FFu),
                    unpack_f10((p >> 22) & 0x3FFu),
                };
                for (int j = 0; j < 3; j++) {
                    if (isnan(c[j])) nan_cnt++;
                    else if (!isfinite(c[j])) inf_cnt++;
                    else if (c[j] > max_val) max_val = c[j];
                }
            }
            assert(max_val < 20.0f);
        } else {
            for (size_t k = 0; k < ntexels; k++) {
                float v = unpack_f16(rd_u16(lin + k * 2u));
                if (isnan(v)) nan_cnt++;
                else if (!isfinite(v)) inf_cnt++;
                else if (fabsf(v) > max_val) max_val = fabsf(v);
            }
        }
        assert(nan_cnt == 0 && inf_cnt == 0);

        free(lin);
        finalize_built_tex(&bt);
    }
    assert(checked_3d >= 4);
    free(dbuf);
}

int main(int argc, char **argv) {
    init_nvn_fns();
    test_packaged_layout_3d_and_2d();
    test_3d_deswizzle_roundtrip_and_mips();

    const char *romfs_dir = argc > 1 ? argv[1] : getenv("OK_ROMFS_DIR");
    if (!romfs_dir || !*romfs_dir) {
        puts("PASS: tegra 3D/2D packaged layout (pl=0x20/0x30/0x40 & 0..5) and roundtrip+mips (ROMFS probes skipped without argv[1]/OK_ROMFS_DIR)");
        return 0;
    }

    static const char *const probe_samples[] = {
        "map/field/W1G3_Observatory.probe.bntx.zst",       // pl=0x40
        "map/battle/Btl_W1G3_ObservatoryA.probe.bntx.zst", // pl=0x40 (had NaN / 6.04e4 before fix)
        "map/battle/Btl_W3G2_DesertA.probe.bntx.zst",      // pl=0x20
        "map/battle/Btl_W1C2_WaterwayA.probe.bntx.zst",    // pl=0x30
        "map/field/W1G3_GondolaLift.probe.bntx.zst",       // pl=0x30 + 2D pl0=0
    };
    for (size_t i = 0; i < sizeof probe_samples / sizeof probe_samples[0]; i++) {
        validate_probe_bntx(romfs_dir, probe_samples[i]);
    }

    puts("PASS: tegra 3D/2D packaged layout (pl=0x20/0x30/0x40 & 0..5), roundtrip+mips, and 5 real ROMFS probe BNTXs");
    return 0;
}
