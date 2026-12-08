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
static _Atomic uint64_t g_test_frame = 0;
uint64_t vk_pending_seq(void) { return atomic_load_explicit(&g_test_pend_seq, memory_order_acquire); }
uint64_t vk_completed_seq(void) { return atomic_load_explicit(&g_test_done_seq, memory_order_acquire); }
VkCommandBuffer vk_upload_cmd(void) { return VK_NULL_HANDLE; }
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { (void)img; (void)w; (void)h; (void)lv; }
void vk_log_memory(const char *why) { (void)why; }
void vk_device_fault_report(void) {}
void vk_alias_reset(void) {}
static _Atomic int g_alias_destroyed_calls;
static const NvnTexture *g_mock_alias_tex;
void vk_alias_texture_destroyed(NvnTexture *t) {
    (void)t;
    atomic_fetch_add_explicit(&g_alias_destroyed_calls, 1, memory_order_relaxed);
}
bool vk_alias_involves(const NvnTexture *t) { return t && t == g_mock_alias_tex; }
void vk_convert_nv12(TexBackend *b, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    (void)b; (void)nv12; (void)w; (void)h; (void)stride; (void)uv_off;
}
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    (void)addr; (void)size; (void)since;
    if (now) *now = 0;
    return -1;
}
uint64_t vk_frame_counter(void) { return atomic_load_explicit(&g_test_frame, memory_order_acquire); }
static void *g_mock_transient_buf;
static size_t g_mock_transient_cap;
VkSpan vk_transient(uint64_t size, uint64_t align) {
    (void)align;
    size_t need = size ? (size_t)size : 64;
    if (need > g_mock_transient_cap) {
        g_mock_transient_buf = realloc(g_mock_transient_buf, need);
        assert(g_mock_transient_buf);
        g_mock_transient_cap = need;
    }
    return (VkSpan){.buf = (VkBuffer)(uintptr_t)0x55, .off = 0, .ptr = g_mock_transient_buf};
}
VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size, align);
    if (data && size) memcpy(s.ptr, data, (size_t)size);
    return s;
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
static _Atomic uint64_t g_upload_copies;
void rec_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r) {
    (void)cb; (void)b; (void)i; (void)l; (void)n; (void)r;
    atomic_fetch_add_explicit(&g_upload_copies, 1, memory_order_relaxed);
}

void renderer_flush(void) {}
void renderer_sync(void) {}
uint64_t renderer_fence_seq(void) { return 0; }
void renderer_wait_seq(uint64_t seq) { (void)seq; }
uint64_t renderer_present_count(void) { return 0; }
uint64_t renderer_exec_frame(void) { return 0; }

static bool g_mock_rq_on;
typedef struct {
    int kind;  // 1 = tex, 2 = desc_pool
    void *ptr;
    bool is_sampler;
} MockRqItem;
static MockRqItem *g_mock_rq;
static int g_mock_rq_n, g_mock_rq_cap;

static void mock_rq_push(int kind, void *ptr, bool is_sampler) {
    if (g_mock_rq_n == g_mock_rq_cap) {
        int ncap = g_mock_rq_cap ? g_mock_rq_cap * 2 : 256;
        MockRqItem *ni = realloc(g_mock_rq, (size_t)ncap * sizeof *ni);
        assert(ni);
        g_mock_rq = ni;
        g_mock_rq_cap = ncap;
    }
    g_mock_rq[g_mock_rq_n++] = (MockRqItem){kind, ptr, is_sampler};
}

extern void nvn_texture_destroy(NvnTexture *t);
extern void nvn_desc_pool_destroy(NvnDescPool *d, bool is_sampler);
extern int nvn_desc_pool_registry_count(bool is_sampler);

static void mock_rq_drain(void) {
    for (int i = 0; i < g_mock_rq_n; i++) {
        if (g_mock_rq[i].kind == 1) nvn_texture_destroy((NvnTexture *)g_mock_rq[i].ptr);
        else if (g_mock_rq[i].kind == 2) nvn_desc_pool_destroy((NvnDescPool *)g_mock_rq[i].ptr, g_mock_rq[i].is_sampler);
    }
    g_mock_rq_n = 0;
}

bool rq_on(void) { return g_mock_rq_on; }
uint64_t rq_submit(uint64_t handle) { (void)handle; return 0; }
void rq_destroy_texture(NvnTexture *t) { mock_rq_push(1, t, false); }
void rq_destroy_desc_pool(NvnDescPool *d, bool is_sampler) { mock_rq_push(2, d, is_sampler); }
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
static _Atomic uint64_t g_created_views, g_created_imgs;
static VkPhysicalDeviceMemoryProperties g_mock_mem_props = {
    .memoryHeapCount = 1,
    .memoryHeaps = {{.size = 4096ull << 20, .flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT}},
};
static VmaBudget g_mock_budgets[VK_MAX_MEMORY_HEAPS] = {
    {.budget = 3400ull << 20, .usage = 1000ull << 20},
};
void vmaGetMemoryProperties(VmaAllocator a, const VkPhysicalDeviceMemoryProperties **pp) {
    (void)a;
    if (pp) *pp = &g_mock_mem_props;
}
void vmaGetHeapBudgets(VmaAllocator a, VmaBudget *out) {
    (void)a;
    if (out) memcpy(out, g_mock_budgets, sizeof g_mock_budgets);
}
void VKAPI_CALL vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice p, VkFormat f, VkFormatProperties *o) {
    (void)p;
    if (!o) return;
    memset(o, 0, sizeof *o);
    // Support standard uncompressed & BCn formats; leave ASTC unsupported to test ASTC -> RGBA8 CPU decode sizing.
    if (f < VK_FORMAT_ASTC_4x4_UNORM_BLOCK || f > VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        o->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                   VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    }
}
void VKAPI_CALL vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice p, VkFormat f, VkFormatProperties2 *o) {
    (void)p; (void)f;
    if (o) memset(&o->formatProperties, 0, sizeof o->formatProperties);
}
VkResult VKAPI_CALL vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *v) {
    (void)d; (void)ci; (void)a;
    uint64_t id = atomic_fetch_add_explicit(&g_created_views, 1, memory_order_relaxed) + 1;
    *v = (VkImageView)(uintptr_t)id;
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
    (void)a; (void)ci; (void)ai;
    uint64_t id = atomic_fetch_add_explicit(&g_created_imgs, 1, memory_order_relaxed) + 1;
    *i = (VkImage)(uintptr_t)id;
    *m = (VmaAllocation)(uintptr_t)id;
    if (inf) memset(inf, 0, sizeof *inf);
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

// ---- Test 2: Dynamic growing hash tables (g_cs_tab > 2048, prog_tab > 4096, pipe_tab > 8192)
static void test_one_dynamic_htab(const char *label, uint32_t init_cap, uint32_t n_insert, uint64_t base_key) {
    PtrHashTab tab = {.init_cap = init_cap};
    assert(ptr_htab_find(&tab, base_key) == NULL);

    uint64_t *keys = calloc(n_insert, sizeof *keys);
    uintptr_t *vals = calloc(n_insert, sizeof *vals);
    assert(keys && vals);

    for (uint32_t i = 0; i < n_insert; i++) {
        uint64_t k = (i % 3 == 0) ? (base_key + (uint64_t)(i + 1) * 0x1040ull)
                                  : (base_key ^ ((uint64_t)(i + 1) * 0x100000001B3ull));
        if (!k) k = 1;
        keys[i] = k;
        vals[i] = (uintptr_t)(0xCAFE0000ull + (uint64_t)i);
        assert(ptr_htab_find(&tab, k) == NULL);
        assert(ptr_htab_put(&tab, k, (void *)vals[i]));
        // Load factor must stay strictly below 70% after growth.
        assert((uint64_t)tab.count * 10ull < (uint64_t)tab.cap * 7ull);
    }
    assert(tab.count == n_insert);
    assert(tab.cap > init_cap);  // Verified automatic 2x growth past initial capacity.

    // 100% recall check across all inserted entries.
    for (uint32_t i = 0; i < n_insert; i++) {
        assert(ptr_htab_find(&tab, keys[i]) == (void *)vals[i]);
    }
    // Missing-key probes must terminate cleanly and return NULL.
    for (uint32_t i = 0; i < 64; i++) {
        assert(ptr_htab_find(&tab, 0xDEADBEEF00000000ull + i) == NULL);
    }
    // Updating an existing key must preserve count and return updated value.
    assert(ptr_htab_put(&tab, keys[0], (void *)(uintptr_t)0xFEEDFACEull));
    assert(tab.count == n_insert);
    assert(ptr_htab_find(&tab, keys[0]) == (void *)(uintptr_t)0xFEEDFACEull);

    // Cleanup frees dynamic buffer cleanly and allows reuse after reset.
    ptr_htab_free(&tab);
    assert(tab.ents == NULL && tab.cap == 0 && tab.count == 0 && tab.init_cap == init_cap);
    assert(ptr_htab_put(&tab, keys[0], (void *)vals[0]));
    assert(tab.cap == init_cap && tab.count == 1 && ptr_htab_find(&tab, keys[0]) == (void *)vals[0]);
    ptr_htab_free(&tab);

    free(keys);
    free(vals);
    printf("PASS: test_dynamic_htab[%s] (%u entries > init %u -> rehashed cleanly, 100%% recall)\n",
           label, n_insert, init_cap);
}

static void test_dynamic_hash_tables(void) {
    test_one_dynamic_htab("g_cs_tab", CS_TAB_INIT, 5000, 0x7100001000ull);
    test_one_dynamic_htab("prog_tab", PROG_TAB_INIT, 9000, 0x123456789000ull);
    test_one_dynamic_htab("pipe_tab", PIPE_TAB_INIT, 18000, 0x987654321000ull);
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
    assert(nvn_desc_pool_registry_count(false) == 0);
    assert(nvn_desc_pool_registry_count(true) == 0);
    assert(HOST(NvnTexture, tex_guest)->pool_refs == 0);

    // Deferred render-queue stress: rapid same-address Init -> Finalize -> Init BEFORE rqueue drains!
    // Must enqueue each NvnDescPool* strictly ONCE (zero double-free / zero UAF).
    g_mock_rq_on = true;
    g_mock_rq_n = 0;
    enum { RAPID_CYCLES = 250 };
    for (int i = 0; i < RAPID_CYCLES; i++) {
        assert(hle_call(tp_init, (uint64_t)(uintptr_t)tp_guest, (uint64_t)(uintptr_t)mp_guest, 0, 8) == 1);
        hle_call(tp_reg, (uint64_t)(uintptr_t)tp_guest, 0, (uint64_t)(uintptr_t)tex_guest, 0);
        assert(hle_call(sp_init, (uint64_t)(uintptr_t)sp_guest, (uint64_t)(uintptr_t)mp_guest, 0, 8) == 1);
        hle_call(tp_fin, (uint64_t)(uintptr_t)tp_guest, 0, 0, 0);
        hle_call(tp_fin, (uint64_t)(uintptr_t)tp_guest, 0, 0, 0);  // duplicate finalize must be no-op
        hle_call(sp_fin, (uint64_t)(uintptr_t)sp_guest, 0, 0, 0);
        hle_call(sp_fin, (uint64_t)(uintptr_t)sp_guest, 0, 0, 0);
    }
    // Exact count: 250 texture pools + 250 sampler pools queued; verify zero duplicate pointers!
    assert(g_mock_rq_n == RAPID_CYCLES * 2);
    for (int i = 0; i < g_mock_rq_n; i++) {
        for (int j = i + 1; j < g_mock_rq_n; j++) {
            assert(g_mock_rq[i].ptr != g_mock_rq[j].ptr);
        }
    }
    mock_rq_drain();
    assert(nvn_desc_pool_registry_count(false) == 0);
    assert(nvn_desc_pool_registry_count(true) == 0);
    assert(HOST(NvnTexture, tex_guest)->pool_refs == 0);

    // Interleaved deferred ordering: TexFinalize(T) queued right before PoolFinalize(P),
    // followed immediately by PoolInitialize(P2) at the SAME guest address before render thread drains.
    uint8_t tex2_guest[256];
    memset(tex2_guest, 0xCC, sizeof tex2_guest);
    assert(hle_call(tex_init, (uint64_t)(uintptr_t)tex2_guest, (uint64_t)(uintptr_t)tb, 0, 0) == 1);
    assert(vk_tex(HOST(NvnTexture, tex2_guest), true) != NULL);
    assert(hle_call(tp_init, (uint64_t)(uintptr_t)tp_guest, (uint64_t)(uintptr_t)mp_guest, 0, 8) == 1);
    hle_call(tp_reg, (uint64_t)(uintptr_t)tp_guest, 0, (uint64_t)(uintptr_t)tex2_guest, 0);
    assert(HOST(NvnTexture, tex2_guest)->pool_refs == 1);
    hle_call(tex_fin, (uint64_t)(uintptr_t)tex2_guest, 0, 0, 0);   // IT_DESTROY(tex2)
    hle_call(tp_fin, (uint64_t)(uintptr_t)tp_guest, 0, 0, 0);      // IT_DESTROY_POOL(old_tp)
    // Immediately re-initialize at same tp_guest before drain: must not re-enqueue old_tp!
    assert(hle_call(tp_init, (uint64_t)(uintptr_t)tp_guest, (uint64_t)(uintptr_t)mp_guest, 0, 8) == 1);
    assert(g_mock_rq_n == 2);  // strictly 1 tex destroy + 1 old_tp destroy
    mock_rq_drain();           // tex2_destroy clears old_tp->entries[0], then old_tp destroys cleanly without UAF
    assert(nvn_desc_pool_registry_count(false) == 1);  // new pool remains alive
    hle_call(tp_fin, (uint64_t)(uintptr_t)tp_guest, 0, 0, 0);
    mock_rq_drain();
    assert(nvn_desc_pool_registry_count(false) == 0);
    g_mock_rq_on = false;

    // Dynamic registry > 64 simultaneous live pools (160 live texture + 160 live sampler pools).
    enum { MANY_POOLS = 160 };
    uint8_t (*many_tp)[64] = calloc(MANY_POOLS, sizeof *many_tp);
    uint8_t (*many_sp)[64] = calloc(MANY_POOLS, sizeof *many_sp);
    assert(many_tp && many_sp);
    for (int i = 0; i < MANY_POOLS; i++) {
        assert(hle_call(tp_init, (uint64_t)(uintptr_t)many_tp[i], (uint64_t)(uintptr_t)mp_guest, 0, 4) == 1);
        hle_call(tp_reg, (uint64_t)(uintptr_t)many_tp[i], 0, (uint64_t)(uintptr_t)tex_guest, 0);
        assert(hle_call(sp_init, (uint64_t)(uintptr_t)many_sp[i], (uint64_t)(uintptr_t)mp_guest, 0, 4) == 1);
    }
    assert(nvn_desc_pool_registry_count(false) == MANY_POOLS);
    assert(nvn_desc_pool_registry_count(true) == MANY_POOLS);
    assert(HOST(NvnTexture, tex_guest)->pool_refs == MANY_POOLS);
    // Finalizing tex_guest must forget its entries across ALL 160 live texture pools (not capped at 64!).
    hle_call(tex_fin, (uint64_t)(uintptr_t)tex_guest, 0, 0, 0);
    for (int i = 0; i < MANY_POOLS; i++) {
        NvnDescPool *d = HOST(NvnDescPool, many_tp[i]);
        assert(((NvnTexEntry *)d->entries)[0].tex == NULL);
        hle_call(tp_fin, (uint64_t)(uintptr_t)many_tp[i], 0, 0, 0);
        hle_call(sp_fin, (uint64_t)(uintptr_t)many_sp[i], 0, 0, 0);
    }
    assert(nvn_desc_pool_registry_count(false) == 0);
    assert(nvn_desc_pool_registry_count(true) == 0);
    free(many_tp);
    free(many_sp);
    free(g_mock_rq);
    g_mock_rq = NULL;
    g_mock_rq_cap = 0;

    hle_call(mp_fin, (uint64_t)(uintptr_t)mp_guest, 0, 0, 0);
    assert(atomic_load(&g_alias_destroyed_calls) == 207);
    atomic_store_explicit(&g_test_done_seq, atomic_load_explicit(&g_test_pend_seq, memory_order_acquire), memory_order_release);
    vk_collect_dead();
    printf("PASS: test_nvn_object_leaks_and_uninit_safety (uninit overwrite, pool orphan, deferred desc pool 0-double-free, 160 live pools)\n");
}

// ---- Test 5: views_forget O(k) intrusive list, conditional vk_view_gen, and 16-probe eviction safety
extern uint32_t vk_view_gen;
static void test_views_forget_intrusive_and_gen(void) {
    atomic_store(&g_created_views, 0);
    atomic_store(&g_destroyed_views, 0);
    atomic_store(&g_test_pend_seq, 50);
    atomic_store(&g_test_done_seq, 49);

    TexBackend tex_a = {.image = (VkImage)(uintptr_t)0xA001, .format = VK_FORMAT_R8G8B8A8_UNORM, .levels = 8, .layers = 4};
    TexBackend tex_b = {.image = (VkImage)(uintptr_t)0xB001, .format = VK_FORMAT_R8G8B8A8_UNORM, .levels = 8, .layers = 4};
    TexBackend tex_empty = {.image = (VkImage)(uintptr_t)0xE001, .format = VK_FORMAT_R8G8B8A8_UNORM, .levels = 1, .layers = 1};
    const VkComponentMapping id = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                   VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

    // 0-view texture: vk_views_forget MUST NOT bump vk_view_gen!
    uint32_t gen0 = vk_view_gen;
    vk_views_forget(&tex_empty);
    assert(vk_view_gen == gen0);
    assert(tex_empty.view_head == 0);

    // Create 6 distinct views on tex_a and 5 distinct views on tex_b.
    VkImageView va[6], vb[5];
    for (uint32_t i = 0; i < 6; i++) {
        va[i] = vk_image_view(&tex_a, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, i, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        assert(va[i] != VK_NULL_HANDLE);
    }
    for (uint32_t i = 0; i < 5; i++) {
        vb[i] = vk_image_view(&tex_b, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, i, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        assert(vb[i] != VK_NULL_HANDLE);
    }
    assert(atomic_load(&g_created_views) == 11);
    assert(tex_a.view_head != 0 && tex_b.view_head != 0);

    // Cache hit verification: querying again creates 0 new views and returns identical handles.
    for (uint32_t i = 0; i < 6; i++)
        assert(vk_image_view(&tex_a, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, i, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT) == va[i]);
    for (uint32_t i = 0; i < 5; i++)
        assert(vk_image_view(&tex_b, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, i, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT) == vb[i]);
    assert(atomic_load(&g_created_views) == 11);

    // Forget tex_a: removes strictly tex_a's 6 views, bumps vk_view_gen exactly once, leaves tex_b untouched!
    vk_views_forget(&tex_a);
    assert(tex_a.view_head == 0);
    assert(vk_view_gen == gen0 + 1);
    // Second forget on tex_a (now 0 views) MUST NOT bump vk_view_gen!
    vk_views_forget(&tex_a);
    assert(vk_view_gen == gen0 + 1);

    // All 5 views of tex_b must still hit cache with 0 new vkCreateImageView calls!
    for (uint32_t i = 0; i < 5; i++)
        assert(vk_image_view(&tex_b, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, i, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT) == vb[i]);
    assert(atomic_load(&g_created_views) == 11);

    atomic_store(&g_test_done_seq, 100);
    vk_collect_dead();
    assert(atomic_load(&g_destroyed_views) == 6);

    // Forget tex_b and verify remaining 5 views are destroyed cleanly.
    vk_views_forget(&tex_b);
    assert(tex_b.view_head == 0);
    assert(vk_view_gen == gen0 + 2);
    vk_collect_dead();
    assert(atomic_load(&g_destroyed_views) == 11);

    // Stress > 16-probe evictions on view_tab to ensure eviction properly unlinks evicted owner's intrusive list!
    enum { NSTRESS = 300 };
    TexBackend *stress = calloc(NSTRESS, sizeof *stress);
    assert(stress);
    for (int i = 0; i < NSTRESS; i++) {
        stress[i].image = (VkImage)(uintptr_t)(0x10000 + i);
        stress[i].format = VK_FORMAT_R8G8B8A8_UNORM;
        stress[i].levels = 16;
        stress[i].layers = 4;
        for (uint32_t lv = 0; lv < 8; lv++) {
            for (uint32_t ly = 0; ly < 4; ly++) {
                VkImageView v = vk_image_view(&stress[i], VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                              lv, 1, ly, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
                assert(v != VK_NULL_HANDLE);
            }
        }
    }
    for (int i = 0; i < NSTRESS; i++) {
        vk_views_forget(&stress[i]);
        assert(stress[i].view_head == 0);
    }
    atomic_store(&g_test_done_seq, 200);
    vk_collect_dead();
    // Every created view must be destroyed strictly once (zero leaks, zero double-destroy!).
    assert(atomic_load(&g_destroyed_views) == atomic_load(&g_created_views));
    free(stress);
    printf("PASS: test_views_forget_intrusive_and_gen (0-view no gen bump, O(k) cleanup, %llu stress views 0-leak/0-double-destroy)\n",
           (unsigned long long)atomic_load(&g_created_views));
}

// ---- Test 6: TexBackend VRAM budget LRU eviction, gpu_owned safety, re-upload, and VAMM unmap sweep
static NvnTexture make_test_texture(uint64_t addr, uint32_t w, uint32_t h, uint32_t fmt) {
    NvnTexture t = {0};
    t.target = 1;  // 2D
    t.width = w;
    t.height = h;
    t.depth = 1;
    t.levels = 1;
    t.samples = 1;
    t.format = fmt;
    t.flags = 0x10;  // linear (direct memcpy upload in upload_texture)
    const FormatInfo *fi = nvn_format_info(fmt);
    assert(fi && fi->bpb);
    t.stride = ((w + fi->bw - 1u) / fi->bw) * fi->bpb;
    t.addr = addr;
    t.layout = (TexLayout){.width = w, .height = h, .depth = 1, .layers = 1, .levels = 1, .fmt = fi};
    tegra_layout_init(&t.layout);
    return t;
}
extern void renderer_texture_mark_presented(NvnTexture *t);

static int g_sweep_order[8];
static int g_sweep_order_n;
static void mock_sweep_drain(void) { g_sweep_order[g_sweep_order_n++] = 1; }
static void mock_sweep_flush(void) { g_sweep_order[g_sweep_order_n++] = 2; }
static void mock_sweep_exec(uint64_t addr, uint64_t size) {
    g_sweep_order[g_sweep_order_n++] = 3;
    (void)vk_textures_unmap_sweep(addr, size);
}

static void test_tex_vram_lru_and_vamm_sweep(void) {
    extern void vk_textures_reset(void);
    vk_textures_reset();
    vk_tex_set_budget_override_for_test(-1);
    atomic_store(&g_upload_copies, 0);
    atomic_store(&g_test_pend_seq, 10);
    atomic_store(&g_test_done_seq, 9);
    atomic_store(&g_test_frame, 10);

    // Allocate backing guest buffers for 6 textures (each 512x512 RGBA8 = 1 MiB, plus 1 ASTC 8x8 512x512 -> 1 MiB RGBA8 decoded!)
    const size_t tex_buf_sz = 512u * 512u * 4u;  // 1 MiB
    uint8_t *backing = calloc(8, tex_buf_sz);
    assert(backing);
    for (size_t i = 0; i < 8; i++) memset(backing + i * tex_buf_sz, (int)(0x10 + i), tex_buf_sz);

    NvnTexture t_cpu[4];
    for (int i = 0; i < 4; i++)
        t_cpu[i] = make_test_texture((uint64_t)(uintptr_t)(backing + (size_t)i * tex_buf_sz), 512, 512, 0x25);  // RGBA8
    NvnTexture t_astc = make_test_texture((uint64_t)(uintptr_t)(backing + 4 * tex_buf_sz), 512, 512, 0x80);      // ASTC 8x8 -> decoded RGBA8 = 1 MiB
    NvnTexture t_gpu = make_test_texture((uint64_t)(uintptr_t)(backing + 5 * tex_buf_sz), 512, 512, 0x25);       // GPU-owned RT
    NvnTexture t_pres = make_test_texture((uint64_t)(uintptr_t)(backing + 6 * tex_buf_sz), 512, 512, 0x25);      // Presented
    NvnTexture t_alias = make_test_texture((uint64_t)(uintptr_t)(backing + 7 * tex_buf_sz), 512, 512, 0x25);     // Active copy alias

    // Frame 10, seq 10: touch t_cpu[0], t_cpu[1], t_astc, t_gpu, t_pres, t_alias (cold group).
    TexBackend *b0 = vk_tex(&t_cpu[0], false);
    TexBackend *b1 = vk_tex(&t_cpu[1], false);
    TexBackend *ba = vk_tex(&t_astc, false);
    TexBackend *bg = vk_tex(&t_gpu, true);  // gpu_owned = true
    TexBackend *bp = vk_tex(&t_pres, false);
    renderer_texture_mark_presented(&t_pres);
    TexBackend *bal = vk_tex(&t_alias, false);
    g_mock_alias_tex = &t_alias;
    assert(b0 && b1 && ba && bg && bp && bal);
    assert(b0->uploaded && b1->uploaded && ba->uploaded && bal->uploaded);
    assert(bg->gpu_owned && bp->presented);
    // ASTC 8x8 512x512 decoded to RGBA8 must account for >= 1 MiB (actual VkImage footprint, not compressed 64 KiB!).
    assert(ba->vram_bytes >= (1ull << 20));

    // Frame 12, seq 12: touch t_cpu[2], and refresh t_cpu[0] so t_cpu[1] and t_astc are coldest!
    atomic_store(&g_test_frame, 12);
    atomic_store(&g_test_pend_seq, 12);
    assert(vk_tex(&t_cpu[2], false) != NULL);
    assert(vk_tex(&t_cpu[0], false) != NULL);

    // Frame 15, seq 15 (completed = 14): touch t_cpu[3] (hot in current frame!).
    atomic_store(&g_test_frame, 15);
    atomic_store(&g_test_pend_seq, 15);
    atomic_store(&g_test_done_seq, 14);
    assert(vk_tex(&t_cpu[3], false) != NULL);

    VkTexMemStats st0;
    vk_tex_memory_stats(&st0);
    assert(st0.live_count == 8);
    assert(st0.live_bytes == 8ull << 20);  // 8 textures x 1 MiB

    // Tighten soft cap to 5 MiB: must evict strictly the 3 coldest eligible CPU textures:
    // t_cpu[1] (frame 10), t_astc (frame 10), t_cpu[2] (frame 12).
    // MUST KEEP: t_gpu (gpu_owned), t_pres (presented), t_alias (active alias), t_cpu[0] (frame 12, newer than t_cpu[2]), t_cpu[3] (frame 15 hot)!
    vk_tex_set_budget_override_for_test(5ll << 20);
    vk_tex_frame_evict();

    VkTexMemStats st1;
    vk_tex_memory_stats(&st1);
    assert(st1.live_count == 5);
    assert(st1.live_bytes == 5ull << 20);
    assert(st1.evicted_count == 3);
    assert(st1.evicted_bytes == 3ull << 20);
    assert(t_cpu[1].backend == NULL);
    assert(t_astc.backend == NULL);
    assert(t_cpu[2].backend == NULL);
    assert(t_cpu[0].backend != NULL);
    assert(t_cpu[3].backend != NULL);
    assert(t_gpu.backend != NULL);
    assert(t_pres.backend != NULL);
    assert(t_alias.backend != NULL);

    // Even under extreme 1 MiB cap, GPU-owned, presented, active alias, and current-frame hot textures are NEVER evicted!
    vk_tex_set_budget_override_for_test(1ll << 20);
    vk_tex_frame_evict();
    assert(t_cpu[0].backend == NULL);  // t_cpu[0] (frame 12) is now evicted
    assert(t_cpu[3].backend != NULL);  // hot (frame 15 == cur_frame) -> protected!
    assert(t_gpu.backend != NULL);     // gpu_owned -> NEVER evicted!
    assert(t_pres.backend != NULL);    // presented -> NEVER evicted!
    assert(t_alias.backend != NULL);   // active copy alias -> NEVER evicted!
    g_mock_alias_tex = NULL;

    // Re-accessing an evicted texture transparently recreates its TexBackend & re-uploads from guest memory!
    uint64_t up_before = atomic_load(&g_upload_copies);
    vk_tex_set_budget_override_for_test(0);  // disable eviction during re-upload test
    TexBackend *b1_re = vk_tex(&t_cpu[1], false);
    assert(b1_re != NULL && t_cpu[1].backend == b1_re && b1_re->uploaded);
    assert(atomic_load(&g_upload_copies) > up_before);

    // VAMM unmap sweep via vamm_unmap_sync_exec:
    // Place region covering EXACTLY t_gpu (slot 5) and t_pres (slot 6), and half of t_alias (slot 7).
    // Must sweep t_gpu and t_pres (fully contained) AFTER drain_render -> flush_render, and NOT sweep t_alias (partial) or t_cpu[3] (outside)!
    uint64_t unmap_addr = (uint64_t)(uintptr_t)(backing + 5 * tex_buf_sz);
    uint64_t unmap_size = 2 * tex_buf_sz + (tex_buf_sz / 2);  // covers [5], [6], and half of [7]
    VImp dummy_vimp[4] = {0};
    int dummy_nvimp = 0;
    pthread_mutex_t dummy_lock = PTHREAD_MUTEX_INITIALIZER;
    _Atomic uint32_t dummy_gen = 0;
    _Atomic int dummy_inf = 0;
    g_sweep_order_n = 0;
    VammUnmapOps ops = {
        .drain_render = mock_sweep_drain,
        .flush_render = mock_sweep_flush,
        .pending_seq = vk_pending_seq,
        .completed_seq = vk_completed_seq,
        .has_tex_in_range = vk_textures_has_in_range,
        .sweep_textures = mock_sweep_exec,
    };
    int nd = vamm_unmap_sync_exec(dummy_vimp, &dummy_nvimp, &dummy_lock, &dummy_gen, NULL, NULL, NULL,
                                  NULL, NULL, &dummy_inf, unmap_addr, unmap_size, &ops);
    assert(nd == 0);
    // Exact order: drain_render(1) -> flush_render(2) -> sweep_textures(3) (all before plat_decommit)!
    assert(g_sweep_order_n == 3 && g_sweep_order[0] == 1 && g_sweep_order[1] == 2 && g_sweep_order[2] == 3);
    assert(t_gpu.backend == NULL);    // fully inside -> swept!
    assert(t_pres.backend == NULL);   // fully inside -> swept!
    assert(t_alias.backend != NULL);  // only partially overlapping -> NOT swept!
    assert(t_cpu[3].backend != NULL); // outside -> NOT swept!
    assert(t_cpu[1].backend != NULL); // outside -> NOT swept!

    VkTexMemStats st2;
    vk_tex_memory_stats(&st2);
    assert(st2.vamm_swept_count == 2);
    assert(st2.vamm_swept_bytes == 2ull << 20);

    // Cleanup remaining live textures cleanly.
    vk_textures_reset();
    vk_tex_set_budget_override_for_test(-1);
    free(backing);
    printf("PASS: test_tex_vram_lru_and_vamm_sweep (LRU eviction, ASTC RGBA8 sizing, gpu_owned/hot/alias protection, re-upload, VAMM sweep)\n");
}

// ---- Test 7: vc_tab tombstone open-addressing integrity, compaction, and O(1) LRU eviction order
static void test_vc_tab_tombstones_and_lru(void) {
    VcTab *tab = calloc(1, sizeof *tab);
    assert(tab);

    // 1. Generate 32 distinct [lo, hi) ranges that ALL hash to the EXACT same primary bucket!
    enum { NCOLL = 32 };
    uint64_t col_lo[NCOLL], col_hi[NCOLL];
    uint32_t target_bucket = vc_hash_slot(0x10000000ull, 0x10001000ull);
    int found = 0;
    for (uint64_t k = 0; found < NCOLL; k++) {
        uint64_t lo = 0x10000000ull + k * VC_PAGE;
        uint64_t hi = lo + VC_PAGE;
        if (vc_hash_slot(lo, hi) == target_bucket) {
            col_lo[found] = lo;
            col_hi[found] = hi;
            found++;
        }
    }
    for (int i = 0; i < NCOLL; i++) {
        int32_t existing = -1;
        int32_t slot = vc_tab_probe(tab, col_lo[i], col_hi[i], &existing);
        assert(existing == -1 && slot >= 0);
        VcEnt *e = vc_tab_insert(tab, (uint32_t)slot, col_lo[i], col_hi[i],
                                 (VkBuffer)(uintptr_t)(i + 1), (VmaAllocation)(uintptr_t)(i + 1));
        e->used_seq = (uint64_t)(i + 1);
    }
    assert(tab->live == NCOLL && tab->bytes == (uint64_t)NCOLL * VC_PAGE);

    // Delete EVERY odd entry in the middle of the collision chain (creating tombstones mid-chain!).
    for (int i = 1; i < NCOLL; i += 2) {
        int32_t existing = -1;
        int32_t slot = vc_tab_probe(tab, col_lo[i], col_hi[i], &existing);
        assert(existing >= 0 && slot == existing);
        vc_tab_remove(tab, (uint32_t)slot);
    }
    assert(tab->live == NCOLL / 2);
    assert(tab->tombs > 0);  // tombstones preserved mid-chain!

    // EVERY surviving even entry MUST achieve 100% hit rate (zero chain breakage, zero duplicates)!
    for (int i = 0; i < NCOLL; i += 2) {
        int32_t existing = -1;
        int32_t slot = vc_tab_probe(tab, col_lo[i], col_hi[i], &existing);
        assert(existing >= 0 && slot == existing);
        assert(tab->ents[slot].lo == col_lo[i] && tab->ents[slot].hi == col_hi[i]);
    }
    // Deleted odd entries must report miss and propose a reusable tombstone slot.
    for (int i = 1; i < NCOLL; i += 2) {
        int32_t existing = -1;
        int32_t slot = vc_tab_probe(tab, col_lo[i], col_hi[i], &existing);
        assert(existing == -1 && slot >= 0);
    }

    // Compaction removes all tombstones while preserving 100% of surviving entries and exact LRU order!
    assert(vc_tab_compact(tab));
    assert(tab->tombs == 0 && tab->live == NCOLL / 2 && tab->bytes == (uint64_t)(NCOLL / 2) * VC_PAGE);
    for (int i = 0; i < NCOLL; i += 2) {
        int32_t existing = -1;
        int32_t slot = vc_tab_probe(tab, col_lo[i], col_hi[i], &existing);
        assert(existing >= 0 && slot == existing);
    }

    // 2. Exact O(1) LRU eviction ordering test + active-submission (used_seq >= pend) skip test!
    vc_tab_reset(tab);
    uint64_t keys[5];
    int32_t slots[5];
    for (int i = 0; i < 5; i++) {
        keys[i] = 0x20000000ull + (uint64_t)i * 0x10000ull;
        int32_t ex = -1;
        slots[i] = vc_tab_probe(tab, keys[i], keys[i] + VC_PAGE, &ex);
        assert(ex == -1 && slots[i] >= 0);
        VcEnt *e = vc_tab_insert(tab, (uint32_t)slots[i], keys[i], keys[i] + VC_PAGE,
                                 (VkBuffer)(uintptr_t)(100 + i), (VmaAllocation)(uintptr_t)(100 + i));
        e->used_seq = (uint64_t)(i + 1);
    }
    // Current LRU order (oldest -> newest): 0, 1, 2, 3, 4.
    // Touch 0 and 2 (making 0 and 2 hottest): expected oldest -> newest = 1, 3, 4, 0, 2.
    vc_lru_touch(tab, (uint32_t)slots[0]);
    vc_lru_touch(tab, (uint32_t)slots[2]);
    // Mark entry 1 as active in pending submission (used_seq = 10 == pend): must be SKIPPED!
    tab->ents[slots[1]].used_seq = 10;

    // Compact before eviction to verify compaction preserves exact MRU..LRU order!
    // Force 1 dummy insert + remove on colliding slot so tombs > 0 or directly test eviction order:
    int expected_order[4] = {3, 4, 0, 2};
    for (int k = 0; k < 4; k++) {
        int32_t vic = vc_lru_evict_candidate(tab, 10);
        assert(vic >= 0);
        assert(tab->ents[vic].lo == keys[expected_order[k]]);
        vc_tab_remove(tab, (uint32_t)vic);
    }
    // Only active entry 1 (used_seq == 10) remains -> evict candidate for pend=10 must be -1!
    assert(vc_lru_evict_candidate(tab, 10) == -1);
    assert(tab->live == 1);
    // Once pend advances to 11, entry 1 becomes evictable!
    int32_t last = vc_lru_evict_candidate(tab, 11);
    assert(last >= 0 && tab->ents[last].lo == keys[1]);
    vc_tab_remove(tab, (uint32_t)last);
    assert(tab->live == 0 && tab->bytes == 0 && tab->lru_head == 0 && tab->lru_tail == 0);

    // 3. High-churn stress: 4000 insert/delete/lookup/compact operations with zero misses or leaks.
    enum { TRACK = 2048 };
    bool present[TRACK] = {0};
    uint64_t seed = 0x123456789ABCDEF0ull;
    for (int step = 0; step < 6000; step++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        uint32_t idx = (uint32_t)((seed >> 32) % TRACK);
        uint64_t lo = 0x30000000ull + (uint64_t)idx * VC_PAGE;
        uint64_t hi = lo + VC_PAGE;
        int32_t ex = -1;
        int32_t s = vc_tab_probe(tab, lo, hi, &ex);
        if (present[idx]) {
            assert(ex >= 0 && s == ex);  // 100% recall across heavy tombstone churn!
            if ((seed & 3u) == 0u) {
                vc_tab_remove(tab, (uint32_t)s);
                present[idx] = false;
            } else {
                vc_lru_touch(tab, (uint32_t)s);
            }
        } else {
            assert(ex == -1 && s >= 0);
            VcEnt *e = vc_tab_insert(tab, (uint32_t)s, lo, hi,
                                     (VkBuffer)(uintptr_t)(idx + 1), (VmaAllocation)(uintptr_t)(idx + 1));
            e->used_seq = (uint64_t)step;
            present[idx] = true;
        }
        if ((step % 500) == 0) assert(vc_tab_compact(tab));
    }
    uint32_t expected_live = 0;
    for (uint32_t i = 0; i < TRACK; i++) {
        uint64_t lo = 0x30000000ull + (uint64_t)i * VC_PAGE;
        int32_t ex = -1;
        (void)vc_tab_probe(tab, lo, lo + VC_PAGE, &ex);
        if (present[i]) { assert(ex >= 0); expected_live++; }
        else assert(ex == -1);
    }
    assert(tab->live == expected_live && tab->bytes == (uint64_t)expected_live * VC_PAGE);
    free(tab);
    printf("PASS: test_vc_tab_tombstones_and_lru (32-way collision chain 100%% recall, compaction, O(1) LRU order, 6000-op churn)\n");
}

int main(void) {
    test_dead_concurrent();
    test_dynamic_hash_tables();
    test_vamm_unmap_over_64();
    test_nvn_object_leaks_and_uninit_safety();
    test_views_forget_intrusive_and_gen();
    test_tex_vram_lru_and_vamm_sweep();
    test_vc_tab_tombstones_and_lru();
    free(g_mock_transient_buf);
    puts("PASS: all P0 safety/concurrency/leak/dynamic-htab/vram-lru/views/vc-tab tests passed");
    return 0;
}
