// Host regression tests for v0.1.0-beta.5 P0 GPU fault & leak fixes:
// 1. Concurrent multi-threaded dead[] enqueue (vk_defer_*) + reclaim (vk_collect_dead) in runtime/nvn/vulkan/textures.c
// 2. g_cs_tab open-addressing hash table > 449 unique Compute shaders (no overflow/eviction) in exec_p0.h
// 3. vamm_unmap_sync_exec > 64 overlapping VImp entries + flush/wait ordering before plat_decommit in exec_p0.h
// 4. NVN object leak & uninitialized guest-memory safety fixes in runtime/nvn/objects.c
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../runtime/hle.h"
#include "../runtime/nvn/astc.h"
#include "../runtime/nvn/nvn.h"
#include "../runtime/nvn/pace.h"
#include "../runtime/nvn/renderer.h"
#include "../runtime/nvn/rqueue.h"
#include "../runtime/nvn/shader_prep.h"
#include "../runtime/nvn/tegra.h"
#include "../runtime/nvn/texpatch.h"
#include "../runtime/nvn/vulkan/exec_p0.h"
#include "../runtime/nvn/vulkan/vk.h"

// ---- PE/ELF/Mach-O HLE section sentinels for resolving NVN(...) entries from runtime/nvn/objects.c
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

static uint64_t hle_call(HostFn fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    Cpu c = {0};
    c.x[0] = a0;
    c.x[1] = a1;
    c.x[2] = a2;
    c.x[3] = a3;
    fn(&c);
    return c.x[0];
}

// ---- Mock runtime / Vulkan environment for linking objects.o + textures.o cleanly
VkG g_vk = {.dev = (VkDevice)(uintptr_t)0x1, .vma = (VmaAllocator)(uintptr_t)0x2};
const char *g_romfs_dir = NULL;
uint64_t rq_trace_t0 = 0;
float g_rs_x = 1.0f, g_rs_y = 1.0f, g_al_x = 1.0f, g_al_y = 1.0f;
uint64_t prof_up_ns = ~0ull, prof_views_created = 0;

void rt_fatal_msg(const char *fmt, ...) { (void)fmt; abort(); }
void rt_fatal_trace(void) { abort(); }
uint64_t plat_now_ns(void) { return 0; }
uint64_t SDL_GetTicksNS(void) { return 0; }
const char *game_level_name(void) { return "test"; }
void ok_fps_sync_state(bool from_present) { (void)from_present; }
void pace_set_present_interval(int interval) { (void)interval; }
void shader_prep_boot(const char *romfs) { (void)romfs; }

void backend_init(void) {}
void backend_execute(uint64_t handle) { (void)handle; }
void backend_present(NvnTexture *tex) { (void)tex; }
void astc_decode_ldr(const uint8_t *blocks, uint32_t width, uint32_t height, uint32_t bw, uint32_t bh,
                     bool srgb, uint8_t *rgba_out) {
    (void)blocks; (void)width; (void)height; (void)bw; (void)bh; (void)srgb; (void)rgba_out;
}
void slow_note_full_hash(void) {}
void slow_note_upload(void) {}
int texpatch_identify(const NvnTexture *t) { (void)t; return -1; }
uint32_t texpatch_generation(void) { return 0; }
void texpatch_apply(int id, uint32_t lv, uint8_t *blocks, uint32_t w, uint32_t h, uint32_t row) {
    (void)id; (void)lv; (void)blocks; (void)w; (void)h; (void)row;
}
extern int nvn_pool_flags_at(uint64_t addr);

static _Atomic uint64_t g_test_pend_seq = 1;
static _Atomic uint64_t g_test_done_seq = 0;
uint64_t vk_pending_seq(void) { return atomic_load_explicit(&g_test_pend_seq, memory_order_acquire); }
uint64_t vk_completed_seq(void) { return atomic_load_explicit(&g_test_done_seq, memory_order_acquire); }
VkCommandBuffer vk_upload_cmd(void) { return VK_NULL_HANDLE; }
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { (void)img; (void)w; (void)h; (void)lv; }
void vk_log_memory(const char *why) { (void)why; }
void vk_device_fault_report(void) {}
void vk_alias_reset(void) {}
static _Atomic int g_alias_destroyed_calls;
void vk_alias_texture_destroyed(NvnTexture *t) {
    (void)t;
    atomic_fetch_add_explicit(&g_alias_destroyed_calls, 1, memory_order_relaxed);
}
void vk_convert_nv12(TexBackend *b, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    (void)b; (void)nv12; (void)w; (void)h; (void)stride; (void)uv_off;
}
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    (void)addr; (void)size; (void)since;
    if (now) *now = 0;
    return -1;
}
uint64_t vk_frame_counter(void) { return 0; }
VkSpan vk_transient(uint64_t size, uint64_t align) { (void)size; (void)align; return (VkSpan){0}; }
VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    (void)data; (void)size; (void)align;
    return (VkSpan){0};
}
void rec_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di) { (void)cb; (void)di; }
void rec_CmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n,
                            const VkImageSubresourceRange *r) {
    (void)cb; (void)i; (void)l; (void)c; (void)n; (void)r;
}
void rec_CmdClearDepthStencilImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *v, uint32_t n,
                                   const VkImageSubresourceRange *r) {
    (void)cb; (void)i; (void)l; (void)v; (void)n; (void)r;
}
void rec_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r) {
    (void)cb; (void)b; (void)i; (void)l; (void)n; (void)r;
}

void renderer_flush(void) {}
void renderer_sync(void) {}
uint64_t renderer_fence_seq(void) { return 0; }
void renderer_wait_seq(uint64_t seq) { (void)seq; }
uint64_t renderer_present_count(void) { return 0; }
uint64_t renderer_exec_frame(void) { return 0; }

bool rq_on(void) { return false; }
uint64_t rq_submit(uint64_t handle) { (void)handle; return 0; }
void rq_destroy_texture(NvnTexture *t) { free(t); }
void rq_destroy_desc_pool(NvnDescPool *d, bool is_sampler) { (void)d; (void)is_sampler; }
void rq_upload(NvnTexture *t, int kind, void *data, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    (void)t; (void)kind; (void)data; (void)w; (void)h; (void)stride; (void)uv_off;
}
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

// ---- Mock Vulkan & VMA destroy/query entry points called by textures.o
static _Atomic uint64_t g_destroyed_views, g_destroyed_bufs, g_destroyed_mems, g_destroyed_imgs;
void VKAPI_CALL vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice p, VkFormat f, VkFormatProperties *o) {
    (void)p; (void)f;
    if (o) memset(o, 0, sizeof *o);
}
void VKAPI_CALL vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice p, VkFormat f, VkFormatProperties2 *o) {
    (void)p; (void)f;
    if (o) memset(&o->formatProperties, 0, sizeof o->formatProperties);
}
VkResult VKAPI_CALL vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *v) {
    (void)d; (void)ci; (void)a;
    *v = (VkImageView)(uintptr_t)1;
    return VK_SUCCESS;
}
void VKAPI_CALL vkDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
    (void)d; (void)v; (void)a;
    atomic_fetch_add_explicit(&g_destroyed_views, 1, memory_order_relaxed);
}
void VKAPI_CALL vkDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    (void)d; (void)b; (void)a;
    atomic_fetch_add_explicit(&g_destroyed_bufs, 1, memory_order_relaxed);
}
void VKAPI_CALL vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)m; (void)a;
    atomic_fetch_add_explicit(&g_destroyed_mems, 1, memory_order_relaxed);
}
VkResult VKAPI_CALL vkCreateSampler(VkDevice d, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *s) {
    (void)d; (void)ci; (void)a;
    *s = (VkSampler)(uintptr_t)1;
    return VK_SUCCESS;
}
VkResult vmaCreateImage(VmaAllocator a, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai,
                        VkImage *i, VmaAllocation *m, VmaAllocationInfo *inf) {
    (void)a; (void)ci; (void)ai; (void)inf;
    *i = (VkImage)(uintptr_t)1;
    *m = (VmaAllocation)(uintptr_t)1;
    return VK_SUCCESS;
}
void vmaDestroyImage(VmaAllocator a, VkImage i, VmaAllocation m) {
    (void)a; (void)i; (void)m;
    atomic_fetch_add_explicit(&g_destroyed_imgs, 1, memory_order_relaxed);
}

// ---- Test 1: Multi-threaded concurrent dead[] enqueue + vk_collect_dead()
extern void vk_collect_dead(void);

typedef struct {
    int tid;
    int count;
    _Atomic bool *go;
} DeadWriterArg;

static void *dead_writer_thread(void *arg) {
    DeadWriterArg *a = arg;
    while (!atomic_load_explicit(a->go, memory_order_acquire)) {}
    for (int i = 0; i < a->count; i++) {
        uintptr_t tag = (uintptr_t)(((uint64_t)(a->tid + 1) << 20) | (uint64_t)(i + 1));
        int kind = (i + a->tid) % 3;
        if (kind == 0) vk_defer_view((VkImageView)tag);
        else if (kind == 1) vk_defer_buffer((VkBuffer)tag, (VkDeviceMemory)tag);
        else vk_defer_image((VkImage)tag, (VmaAllocation)tag);
        if ((i & 63) == 0) atomic_fetch_add_explicit(&g_test_pend_seq, 1, memory_order_release);
    }
    return NULL;
}

typedef struct {
    _Atomic bool *stop;
} DeadCollectorArg;

static void *dead_collector_thread(void *arg) {
    DeadCollectorArg *a = arg;
    while (!atomic_load_explicit(a->stop, memory_order_acquire)) {
        uint64_t p = atomic_load_explicit(&g_test_pend_seq, memory_order_acquire);
        if (p > 2) atomic_store_explicit(&g_test_done_seq, p - 2, memory_order_release);
        vk_collect_dead();
        usleep(50);
    }
    return NULL;
}

static void test_dead_concurrent(void) {
    atomic_store(&g_destroyed_views, 0);
    atomic_store(&g_destroyed_bufs, 0);
    atomic_store(&g_destroyed_mems, 0);
    atomic_store(&g_destroyed_imgs, 0);
    atomic_store(&g_test_pend_seq, 10);
    atomic_store(&g_test_done_seq, 5);

    enum { NWRITERS = 4, PER_WRITER = 2000 };
    _Atomic bool go = false, stop = false;
    pthread_t wt[NWRITERS], ct;
    DeadWriterArg wa[NWRITERS];
    DeadCollectorArg ca = {&stop};

    pthread_create(&ct, NULL, dead_collector_thread, &ca);
    for (int i = 0; i < NWRITERS; i++) {
        wa[i] = (DeadWriterArg){i, PER_WRITER, &go};
        pthread_create(&wt[i], NULL, dead_writer_thread, &wa[i]);
    }
    atomic_store(&go, true);
    for (int i = 0; i < NWRITERS; i++) pthread_join(wt[i], NULL);
    atomic_store(&stop, true);
    pthread_join(ct, NULL);

    uint64_t max_p = atomic_load(&g_test_pend_seq) + 100;
    atomic_store(&g_test_done_seq, max_p);
    vk_collect_dead();

    uint64_t exp_views = 0, exp_bufs = 0, exp_imgs = 0;
    for (int tid = 0; tid < NWRITERS; tid++) {
        for (int i = 0; i < PER_WRITER; i++) {
            int kind = (i + tid) % 3;
            if (kind == 0) exp_views++;
            else if (kind == 1) exp_bufs++;
            else exp_imgs++;
        }
    }
    assert(atomic_load(&g_destroyed_views) == exp_views);
    assert(atomic_load(&g_destroyed_bufs) == exp_bufs);
    assert(atomic_load(&g_destroyed_mems) == exp_bufs);
    assert(atomic_load(&g_destroyed_imgs) == exp_imgs);
    printf("PASS: test_dead_concurrent (%d deferred+collected across %d threads cleanly)\n", NWRITERS * PER_WRITER, NWRITERS + 1);
}

// ---- Test 2: g_cs_tab > 449 unique Compute shaders without overflow
static void test_cs_tab_no_overflow(void) {
    assert(CS_TAB == 2048u);
    CsEnt *tab = calloc(CS_TAB, sizeof *tab);
    assert(tab);
    int n_live = 0;
    enum { NCASES = 1200 };  // >> 449 unique Compute shaders in Origami King
    uintptr_t *progs = calloc(NCASES, sizeof *progs);
    uint64_t *addrs = calloc(NCASES, sizeof *addrs);
    assert(progs && addrs);

    for (int i = 0; i < NCASES; i++) {
        // Mix contiguous Switch guest code addresses and forced same-bucket collision patterns.
        uint64_t a = (i < 900) ? (0x7100001000ull + (uint64_t)i * 0x1040ull)
                               : (0x2080000000ull + ((uint64_t)(i - 900) << 12));
        addrs[i] = a;
        progs[i] = (uintptr_t)(0xCAFE0000ull + (uint64_t)i);

        uint32_t slot = 0;
        bool has_slot = false;
        void *hit = cs_tab_lookup(tab, CS_TAB, a, &slot, &has_slot);
        assert(hit == NULL && has_slot);
        assert(cs_tab_insert(tab, CS_TAB, &n_live, a, (void *)progs[i], slot, has_slot));
    }
    assert(n_live == NCASES);

    for (int i = 0; i < NCASES; i++) {
        uint32_t slot = 0;
        bool has_slot = false;
        void *hit = cs_tab_lookup(tab, CS_TAB, addrs[i], &slot, &has_slot);
        assert(hit == (void *)progs[i]);
    }

    // Verify full-table saturation terminates cleanly without infinite loop.
    memset(tab, 0, CS_TAB * sizeof *tab);
    n_live = 0;
    for (uint32_t i = 0; i < CS_TAB; i++) {
        uint64_t a = 0x5000000000ull + (uint64_t)(i + 1) * 0x100ull;
        uint32_t slot = 0;
        bool has_slot = false;
        assert(cs_tab_lookup(tab, CS_TAB, a, &slot, &has_slot) == NULL && has_slot);
        assert(cs_tab_insert(tab, CS_TAB, &n_live, a, (void *)(uintptr_t)(i + 1), slot, has_slot));
    }
    uint32_t slot = 0;
    bool has_slot = true;
    assert(cs_tab_lookup(tab, CS_TAB, 0x9999999000ull, &slot, &has_slot) == NULL && !has_slot);
    assert(!cs_tab_insert(tab, CS_TAB, &n_live, 0x9999999000ull, (void *)1, slot, has_slot));

    free(addrs);
    free(progs);
    free(tab);
    printf("PASS: test_cs_tab_no_overflow (%d unique Compute programs + %u saturation bound)\n", NCASES, CS_TAB);
}

// ---- Test 3: VAMM > 64 VImp entries unmap cleanup & sync/flush/wait ordering before decommit
static VImp g_vimp[VIMP_MAX];
static int g_nvimp;
static pthread_mutex_t g_vimp_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t g_gc_gen = 1;
static _Atomic int g_copy_count;
static int g_gc_imported;
static uint64_t g_gc_imported_bytes;
static VImpUnmapHist g_hist[VIMP_UNMAP_HIST];
static uint32_t g_hist_n;
static _Atomic int g_touch_inflight;

static uint64_t g_mock_pending = 10, g_mock_submitted = 8, g_mock_completed = 5;
static bool g_mock_drained, g_mock_flushed, g_mock_wait_sub, g_mock_wait_gpu;
static int g_mock_destroyed;
static uint64_t g_mock_wait_target;

static void mock_drain(void) {
    g_mock_drained = true;
    // Simulate concurrent vamm_touch thread finishing right during drain and inserting an entry.
    if (atomic_load(&g_touch_inflight) > 0) {
        pthread_mutex_lock(&g_vimp_lock);
        if (g_nvimp < VIMP_MAX) {
            g_vimp[g_nvimp++] = (VImp){0x2090000000ull, 0x10000, (VkBuffer)(uintptr_t)999,
                                       (VkDeviceMemory)(uintptr_t)999, 0xA0000000ull, g_mock_pending, 999, NULL, 0};
            g_gc_imported++;
            g_gc_imported_bytes += 0x10000;
        }
        pthread_mutex_unlock(&g_vimp_lock);
        atomic_store(&g_touch_inflight, 0);
    }
}
static void mock_flush(void) {
    assert(g_mock_drained);
    assert(g_mock_destroyed == 0);  // must flush BEFORE destroying any VImp buffers
    g_mock_flushed = true;
    g_mock_submitted = g_mock_pending;
    g_mock_completed = g_mock_pending;
    g_mock_pending++;
}
static uint64_t mock_pending(void) { return g_mock_pending; }
static uint64_t mock_completed(void) { return g_mock_completed; }
static void mock_wait_sub(uint64_t s) {
    assert(g_mock_drained);
    assert(g_mock_destroyed == 0);
    g_mock_wait_sub = true;
    if (g_mock_submitted < s) g_mock_submitted = s;
}
static void mock_wait_seq(uint64_t s) {
    assert(g_mock_drained);
    assert(g_mock_destroyed == 0);
    g_mock_wait_gpu = true;
    g_mock_wait_target = s;
    if (g_mock_completed < s) g_mock_completed = s;
}
static void mock_destroy_buf(VkBuffer b, VkDeviceMemory m) {
    (void)b; (void)m;
    // GPU MUST be done with all flushed/waited submissions before buffer destruction & plat_decommit!
    assert(g_mock_flushed || g_mock_completed >= g_mock_wait_target);
    g_mock_destroyed++;
}
static bool mock_stopping(void) { return false; }

static void test_vamm_unmap_over_64(void) {
    static const VammUnmapOps ops = {
        .drain_render = mock_drain,
        .flush_render = mock_flush,
        .pending_seq = mock_pending,
        .completed_seq = mock_completed,
        .wait_submitted = mock_wait_sub,
        .wait_seq = mock_wait_seq,
        .destroy_buf = mock_destroy_buf,
        .is_stopping = mock_stopping,
    };

    // Case A: 200 overlapping VImp spans (> 64!) + 10 non-overlapping spans, mixing last_seq >= cur_pending
    memset(g_vimp, 0, sizeof g_vimp);
    g_nvimp = 0;
    atomic_store(&g_gc_gen, 1);
    atomic_store(&g_copy_count, 0);
    g_gc_imported = 0;
    g_gc_imported_bytes = 0;
    g_hist_n = 0;
    atomic_store(&g_touch_inflight, 0);
    g_mock_pending = 10; g_mock_submitted = 8; g_mock_completed = 5;
    g_mock_drained = g_mock_flushed = g_mock_wait_sub = g_mock_wait_gpu = false;
    g_mock_destroyed = 0; g_mock_wait_target = 0;

    uint64_t target_lo = 0x2010000000ull;
    for (int i = 0; i < 200; i++) {
        uint64_t seq = (i % 10 == 0) ? 10 : (uint64_t)(4 + (i % 5));  // includes cur_pending=10
        void *mp = (i % 7 == 0) ? (void *)(uintptr_t)0x1234 : NULL;
        if (mp) atomic_fetch_add(&g_copy_count, 1);
        g_vimp[g_nvimp++] = (VImp){target_lo + (uint64_t)i * 0x2000ull, 0x1000ull,
                                   (VkBuffer)(uintptr_t)(i + 1), (VkDeviceMemory)(uintptr_t)(i + 1),
                                   0x63900000000ull + (uint64_t)i * 0x1000ull, seq, (uint32_t)(i + 1), mp, 0};
        g_gc_imported++;
        g_gc_imported_bytes += 0x1000ull;
    }
    for (int i = 0; i < 10; i++) {
        g_vimp[g_nvimp++] = (VImp){0x2180000000ull + (uint64_t)i * 0x10000ull, 0x4000ull,
                                   (VkBuffer)(uintptr_t)(500 + i), (VkDeviceMemory)(uintptr_t)(500 + i),
                                   0x70000000000ull + (uint64_t)i * 0x10000ull, 10, (uint32_t)(500 + i), NULL, 0};
        g_gc_imported++;
        g_gc_imported_bytes += 0x4000ull;
    }

    int nd = vamm_unmap_sync_exec(g_vimp, &g_nvimp, &g_vimp_lock, &g_gc_gen, &g_copy_count, &g_gc_imported,
                                  &g_gc_imported_bytes, g_hist, &g_hist_n, &g_touch_inflight,
                                  target_lo, 200ull * 0x2000ull, &ops);
    assert(nd == 200);
    assert(g_nvimp == 10);
    assert(g_gc_imported == 10);
    assert(g_gc_imported_bytes == 10ull * 0x4000ull);
    assert(atomic_load(&g_copy_count) == 0);
    assert(atomic_load(&g_gc_gen) == 201u);
    assert(g_mock_drained && g_mock_flushed);
    assert(g_mock_destroyed == 200);
    assert(g_mock_completed >= 10);
    assert(!vimp_has_overlap(g_vimp, g_nvimp, &g_vimp_lock, target_lo, 200ull * 0x2000ull));

    // Case B: 100 overlapping entries all with last_seq < cur_pending (wait path without full flush)
    g_nvimp = 0; g_gc_imported = 0; g_gc_imported_bytes = 0;
    g_mock_pending = 20; g_mock_submitted = 17; g_mock_completed = 12;
    g_mock_drained = g_mock_flushed = g_mock_wait_sub = g_mock_wait_gpu = false;
    g_mock_destroyed = 0; g_mock_wait_target = 0;
    for (int i = 0; i < 100; i++) {
        g_vimp[g_nvimp++] = (VImp){target_lo + (uint64_t)i * 0x1000ull, 0x1000ull,
                                   (VkBuffer)(uintptr_t)(i + 1), (VkDeviceMemory)(uintptr_t)(i + 1),
                                   0x64000000000ull + (uint64_t)i * 0x1000ull, (uint64_t)(10 + (i % 9)),
                                   (uint32_t)(i + 1), NULL, 0};
        g_gc_imported++;
        g_gc_imported_bytes += 0x1000ull;
    }
    nd = vamm_unmap_sync_exec(g_vimp, &g_nvimp, &g_vimp_lock, &g_gc_gen, &g_copy_count, &g_gc_imported,
                              &g_gc_imported_bytes, g_hist, &g_hist_n, &g_touch_inflight,
                              target_lo, 100ull * 0x1000ull, &ops);
    assert(nd == 100);
    assert(g_nvimp == 0);
    assert(g_mock_drained && !g_mock_flushed && g_mock_wait_sub && g_mock_wait_gpu);
    assert(g_mock_wait_target == 18 && g_mock_completed >= 18);
    assert(g_mock_destroyed == 100);

    // Case C: Concurrent vamm_touch_inflight catches late insertion via drain_render
    g_nvimp = 0; g_gc_imported = 0; g_gc_imported_bytes = 0;
    g_mock_pending = 25; g_mock_submitted = 24; g_mock_completed = 24;
    g_mock_drained = g_mock_flushed = g_mock_wait_sub = g_mock_wait_gpu = false;
    g_mock_destroyed = 0; g_mock_wait_target = 0;
    atomic_store(&g_touch_inflight, 1);
    nd = vamm_unmap_sync_exec(g_vimp, &g_nvimp, &g_vimp_lock, &g_gc_gen, &g_copy_count, &g_gc_imported,
                              &g_gc_imported_bytes, g_hist, &g_hist_n, &g_touch_inflight,
                              0x2090000000ull, 0x10000, &ops);
    assert(nd == 1 && g_nvimp == 0 && g_mock_flushed && g_mock_destroyed == 1);
    printf("PASS: test_vamm_unmap_over_64 (200-span flush, 100-span wait, and vamm_touch_inflight race protection)\n");
}

// ---- Test 4: objects.c leaks & uninitialized guest-memory safety
static void test_nvn_object_leaks_and_uninit_safety(void) {
    HostFn mpb_def = find_hle("nvnMemoryPoolBuilderSetDefaults");
    HostFn mpb_sto = find_hle("nvnMemoryPoolBuilderSetStorage");
    HostFn mp_init = find_hle("nvnMemoryPoolInitialize");
    HostFn mp_fin = find_hle("nvnMemoryPoolFinalize");
    HostFn tb_def = find_hle("nvnTextureBuilderSetDefaults");
    HostFn tb_size = find_hle("nvnTextureBuilderSetSize2D");
    HostFn tb_fmt = find_hle("nvnTextureBuilderSetFormat");
    HostFn tb_sto = find_hle("nvnTextureBuilderSetStorage");
    HostFn tex_init = find_hle("nvnTextureInitialize");
    HostFn tex_fin = find_hle("nvnTextureFinalize");
    HostFn tp_init = find_hle("nvnTexturePoolInitialize");
    HostFn tp_reg = find_hle("nvnTexturePoolRegisterTexture");
    HostFn tp_fin = find_hle("nvnTexturePoolFinalize");
    HostFn sp_init = find_hle("nvnSamplerPoolInitialize");
    HostFn sp_fin = find_hle("nvnSamplerPoolFinalize");

    uint8_t mpb[64], mp_guest[64], tb[256], tex_guest[256], tp_guest[64], sp_guest[64];
    uint8_t fake_storage[4096];

    // Fill guest texture struct with 0xCC poison bytes (must NEVER be dereferenced on nvnTextureInitialize!).
    memset(tex_guest, 0xCC, sizeof tex_guest);
    hle_call(mpb_def, (uint64_t)(uintptr_t)mpb, 0, 0, 0);
    hle_call(mpb_sto, (uint64_t)(uintptr_t)mpb, (uint64_t)(uintptr_t)fake_storage, sizeof fake_storage, 0);
    assert(hle_call(mp_init, (uint64_t)(uintptr_t)mp_guest, (uint64_t)(uintptr_t)mpb, 0, 0) == 1);

    hle_call(tb_def, (uint64_t)(uintptr_t)tb, 0, 0, 0);
    hle_call(tb_size, (uint64_t)(uintptr_t)tb, 16, 16, 0);
    hle_call(tb_fmt, (uint64_t)(uintptr_t)tb, 0x25, 0, 0);
    hle_call(tb_sto, (uint64_t)(uintptr_t)tb, (uint64_t)(uintptr_t)mp_guest, 0, 0);

    atomic_store(&g_alias_destroyed_calls, 0);
    for (int i = 0; i < 200; i++) {
        assert(hle_call(tex_init, (uint64_t)(uintptr_t)tex_guest, (uint64_t)(uintptr_t)tb, 0, 0) == 1);
        assert(vk_tex(HOST(NvnTexture, tex_guest), true) != NULL);
    }
    // 199 overwritten textures must already be destroyed via host registry!
    assert(atomic_load(&g_alias_destroyed_calls) == 199);

    // Double finalize must destroy strictly once (200 total) and never double-free.
    hle_call(tex_fin, (uint64_t)(uintptr_t)tex_guest, 0, 0, 0);
    hle_call(tex_fin, (uint64_t)(uintptr_t)tex_guest, 0, 0, 0);
    assert(atomic_load(&g_alias_destroyed_calls) == 200);

    // Orphan textures cleaned when nvnMemoryPoolFinalize runs without explicit nvnTextureFinalize,
    // and cycling > 300 memory pools cleanly removes finalized entries from pools list.
    uint8_t orphan_tex[256];
    for (int i = 0; i < 300; i++) {
        memset(mp_guest, 0xAA, sizeof mp_guest);
        assert(hle_call(mp_init, (uint64_t)(uintptr_t)mp_guest, (uint64_t)(uintptr_t)mpb, 0, 0) == 1);
        if (i < 5) {
            memset(orphan_tex, 0xDD, sizeof orphan_tex);
            assert(hle_call(tex_init, (uint64_t)(uintptr_t)orphan_tex, (uint64_t)(uintptr_t)tb, 0, 0) == 1);
            assert(vk_tex(HOST(NvnTexture, orphan_tex), true) != NULL);
        }
        hle_call(mp_fin, (uint64_t)(uintptr_t)mp_guest, 0, 0, 0);
        if (i < 5) {
            // Subsequent finalize on already-orphaned guest struct must not double-free!
            hle_call(tex_fin, (uint64_t)(uintptr_t)orphan_tex, 0, 0, 0);
        }
    }
    assert(atomic_load(&g_alias_destroyed_calls) == 205);
    assert(nvn_pool_flags_at((uint64_t)(uintptr_t)fake_storage) == -1);

    // 200 cycles of nvnTexturePoolInitialize/Finalize & nvnSamplerPoolInitialize/Finalize (> 64 registry capacity)
    assert(hle_call(mp_init, (uint64_t)(uintptr_t)mp_guest, (uint64_t)(uintptr_t)mpb, 0, 0) == 1);
    assert(hle_call(tex_init, (uint64_t)(uintptr_t)tex_guest, (uint64_t)(uintptr_t)tb, 0, 0) == 1);
    assert(vk_tex(HOST(NvnTexture, tex_guest), true) != NULL);
    for (int i = 0; i < 200; i++) {
        memset(tp_guest, 0xEE, sizeof tp_guest);
        memset(sp_guest, 0xFF, sizeof sp_guest);
        assert(hle_call(tp_init, (uint64_t)(uintptr_t)tp_guest, (uint64_t)(uintptr_t)mp_guest, 0, 16) == 1);
        hle_call(tp_reg, (uint64_t)(uintptr_t)tp_guest, 0, (uint64_t)(uintptr_t)tex_guest, 0);
        assert(hle_call(sp_init, (uint64_t)(uintptr_t)sp_guest, (uint64_t)(uintptr_t)mp_guest, 0, 16) == 1);
        hle_call(tp_fin, (uint64_t)(uintptr_t)tp_guest, 0, 0, 0);
        hle_call(sp_fin, (uint64_t)(uintptr_t)sp_guest, 0, 0, 0);
    }
    extern NvnDescPool *g_texture_pools[64], *g_sampler_pools[64];
    for (int i = 0; i < 64; i++) {
        assert(g_texture_pools[i] == NULL);
        assert(g_sampler_pools[i] == NULL);
    }
    assert(HOST(NvnTexture, tex_guest)->pool_refs == 0);
    hle_call(tex_fin, (uint64_t)(uintptr_t)tex_guest, 0, 0, 0);
    hle_call(mp_fin, (uint64_t)(uintptr_t)mp_guest, 0, 0, 0);
    assert(atomic_load(&g_alias_destroyed_calls) == 206);
    atomic_store_explicit(&g_test_done_seq, atomic_load_explicit(&g_test_pend_seq, memory_order_acquire), memory_order_release);
    vk_collect_dead();
    printf("PASS: test_nvn_object_leaks_and_uninit_safety (uninit overwrite, pool orphan, 200x desc pools)\n");
}

int main(void) {
    test_dead_concurrent();
    test_cs_tab_no_overflow();
    test_vamm_unmap_over_64();
    test_nvn_object_leaks_and_uninit_safety();
    puts("PASS: all v0.1.0-beta.5 P0 safety/concurrency/leak tests passed");
    return 0;
}
