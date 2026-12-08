// Shared P0 helpers for runtime/nvn/vulkan/exec.c (compute table & VAMM unmap sync),
// kept standalone so host unit tests exercise the exact production data structures and protocol.
#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#if __has_include(<vma/vk_mem_alloc.h>)
#include <vma/vk_mem_alloc.h>
#else
#include <vk_mem_alloc.h>
#endif

// ================================================================== dynamically growing open-addressing hash table
// Shared by prog_tab, pipe_tab, and g_cs_tab in exec.c. Keys are strictly non-zero (callers map 0 -> 1);
// entries store heap pointers (Prog*, Pipe*, CsProg*), so 2x rehash at 70% load never invalidates object pointers
// and bounded linear probing guarantees O(1) lookup without infinite-loop or full-table drop/leak risks.
#define PROG_TAB_INIT 4096u
#define PIPE_TAB_INIT 8192u
#define CS_TAB_INIT   2048u

typedef struct {
    uint64_t key;
    void *val;
} PtrHashEnt;

typedef struct {
    PtrHashEnt *ents;
    uint32_t cap;       // 0 (unallocated) or power of two
    uint32_t count;     // live entries (key != 0)
    uint32_t init_cap;  // power-of-two capacity on first insert
} PtrHashTab;

static inline uint32_t ptr_htab_hash(uint64_t key) {
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h ^ (h >> 32));
}

static inline bool ptr_htab_rehash(PtrHashTab *t, uint32_t new_cap) {
    if (!t || !new_cap || (new_cap & (new_cap - 1u)) != 0 || new_cap <= t->cap || new_cap > (1u << 28))
        return false;
    PtrHashEnt *ne = calloc((size_t)new_cap, sizeof *ne);
    if (!ne) return false;
    uint32_t mask = new_cap - 1u;
    for (uint32_t i = 0; i < t->cap; i++) {
        uint64_t k = t->ents[i].key;
        if (!k) continue;
        uint32_t s = ptr_htab_hash(k) & mask;
        while (ne[s].key) s = (s + 1u) & mask;
        ne[s] = t->ents[i];
    }
    free(t->ents);
    t->ents = ne;
    t->cap = new_cap;
    return true;
}

static inline void *ptr_htab_find(const PtrHashTab *t, uint64_t key) {
    if (!t || !t->ents || !t->cap || !key) return NULL;
    uint32_t mask = t->cap - 1u;
    uint32_t slot = ptr_htab_hash(key) & mask;
    for (uint32_t probe = 0; probe < t->cap; probe++, slot = (slot + 1u) & mask) {
        uint64_t k = t->ents[slot].key;
        if (!k) return NULL;
        if (k == key) return t->ents[slot].val;
    }
    return NULL;
}

static inline bool ptr_htab_put(PtrHashTab *t, uint64_t key, void *val) {
    if (!t || !key) return false;
    if (!t->cap) {
        uint32_t ic = t->init_cap ? t->init_cap : 64u;
        if (!ptr_htab_rehash(t, ic)) return false;
    } else if ((uint64_t)(t->count + 1u) * 10ull >= (uint64_t)t->cap * 7ull) {
        uint32_t ncap = t->cap <= (1u << 27) ? (t->cap * 2u) : 0u;
        if (!ptr_htab_rehash(t, ncap) && t->count >= t->cap) return false;
    }
    uint32_t mask = t->cap - 1u;
    uint32_t slot = ptr_htab_hash(key) & mask;
    for (uint32_t probe = 0; probe < t->cap; probe++, slot = (slot + 1u) & mask) {
        uint64_t k = t->ents[slot].key;
        if (k == key) {
            t->ents[slot].val = val;
            return true;
        }
        if (!k) {
            t->ents[slot].key = key;
            t->ents[slot].val = val;
            t->count++;
            return true;
        }
    }
    return false;
}

static inline void ptr_htab_free(PtrHashTab *t) {
    if (!t) return;
    free(t->ents);
    t->ents = NULL;
    t->cap = 0;
    t->count = 0;
}

// ================================================================== VAMM sparse BDA entries & safe unmap sync
#define VIMP_MAX 1024
#define VIMP_UNMAP_HIST 128

typedef struct {
    uint64_t addr, size;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint64_t bda;
    uint64_t last_seq;
    uint32_t id;
    void *mapped;
    uint32_t copy_gen;
} VImp;

typedef struct {
    uint64_t addr, size, bda, last_seq;
    uint32_t id;
    bool mapped;
} VImpUnmapHist;

typedef struct {
    void (*drain_render)(void);
    void (*flush_render)(void);
    uint64_t (*pending_seq)(void);
    uint64_t (*completed_seq)(void);
    void (*wait_submitted)(uint64_t seq);
    void (*wait_seq)(uint64_t seq);
    void (*destroy_buf)(VkBuffer buf, VkDeviceMemory mem);
    bool (*is_stopping)(void);
    void (*note_unmap)(uint64_t addr, uint64_t size, int ndead, uint64_t wait_s, bool flushed);
    bool (*has_tex_in_range)(uint64_t addr, uint64_t size);
    void (*sweep_textures)(uint64_t addr, uint64_t size);
} VammUnmapOps;

static inline bool vimp_has_overlap(const VImp *vimp, int nvimp, pthread_mutex_t *vimp_lock, uint64_t addr, uint64_t size) {
    if (!size) return false;
    uint64_t end = addr + size;
    bool hit = false;
    pthread_mutex_lock(vimp_lock);
    for (int i = 0; i < nvimp; i++) {
        if (vimp[i].addr < end && vimp[i].addr + vimp[i].size > addr) {
            hit = true;
            break;
        }
    }
    pthread_mutex_unlock(vimp_lock);
    return hit;
}

// Drain render translation, remove ALL overlapping VImp entries (growing past 64 dynamically),
// flush/wait for any in-flight GPU work referencing them, then destroy their Vulkan buffers/memory.
static inline int vamm_unmap_sync_exec(
    VImp *vimp, int *nvimp, pthread_mutex_t *vimp_lock,
    _Atomic uint32_t *gc_gen, _Atomic int *vamm_copy_count,
    int *gc_imported, uint64_t *gc_imported_bytes,
    VImpUnmapHist *hist, uint32_t *hist_n,
    const _Atomic int *vamm_touch_inflight,
    uint64_t addr, uint64_t size, const VammUnmapOps *ops) {
    if (!size) return 0;
    bool inflight = vamm_touch_inflight && atomic_load_explicit(vamm_touch_inflight, memory_order_seq_cst) > 0;
    bool vimp_hit = vimp_has_overlap(vimp, *nvimp, vimp_lock, addr, size);
    bool tex_hit = ops->has_tex_in_range && ops->has_tex_in_range(addr, size);
    if (!inflight && !vimp_hit && !tex_hit) return 0;
    if (ops->is_stopping && ops->is_stopping()) return 0;

    if (ops->drain_render) ops->drain_render();
    if (ops->is_stopping && ops->is_stopping()) return 0;

    uint64_t end = addr + size;
    VImp dead_stack[64];
    VImp *dead = dead_stack;
    int dead_cap = (int)(sizeof dead_stack / sizeof dead_stack[0]);
    int ndead = 0;

    pthread_mutex_lock(vimp_lock);
    for (int i = *nvimp - 1; i >= 0; i--) {
        if (vimp[i].addr < end && vimp[i].addr + vimp[i].size > addr) {
            if (ndead == dead_cap) {
                int ncap = dead_cap * 2;
                VImp *nd = (dead == dead_stack) ? malloc((size_t)ncap * sizeof *nd)
                                                : realloc(dead, (size_t)ncap * sizeof *nd);
                if (!nd) {
                    if (dead != dead_stack) free(dead);
                    pthread_mutex_unlock(vimp_lock);
                    return -1;
                }
                if (dead == dead_stack) memcpy(nd, dead_stack, (size_t)ndead * sizeof *nd);
                dead = nd;
                dead_cap = ncap;
            }
            dead[ndead++] = vimp[i];
            if (hist && hist_n) {
                VImpUnmapHist *h = &hist[(*hist_n)++ & (VIMP_UNMAP_HIST - 1u)];
                *h = (VImpUnmapHist){vimp[i].addr, vimp[i].size, vimp[i].bda, vimp[i].last_seq,
                                     vimp[i].id, vimp[i].mapped != NULL};
            }
            if (vimp[i].mapped && vamm_copy_count)
                atomic_fetch_sub_explicit(vamm_copy_count, 1, memory_order_relaxed);
            if (gc_imported_bytes) *gc_imported_bytes -= vimp[i].size;
            if (gc_imported) (*gc_imported)--;
            vimp[i] = vimp[--(*nvimp)];
            if (gc_gen) atomic_fetch_add_explicit(gc_gen, 1, memory_order_release);
        }
    }
    pthread_mutex_unlock(vimp_lock);

    bool flushed_all = false;
    if (ndead > 0) {
        uint64_t cur_pending = ops->pending_seq();
        uint64_t wait_s = 0;
        bool need_flush = false;
        for (int i = 0; i < ndead; i++) {
            if (dead[i].last_seq >= cur_pending) need_flush = true;
            else if (dead[i].last_seq > wait_s) wait_s = dead[i].last_seq;
        }
        if (ops->note_unmap) ops->note_unmap(addr, size, ndead, wait_s, need_flush);

        if (!ops->is_stopping || !ops->is_stopping()) {
            if (need_flush) {
                if (ops->flush_render) {
                    ops->flush_render();
                    flushed_all = true;
                }
            } else if (wait_s) {
                if (ops->wait_submitted) ops->wait_submitted(wait_s);
                if (!ops->completed_seq || wait_s > ops->completed_seq()) {
                    if (ops->wait_seq) ops->wait_seq(wait_s);
                }
            }
        }

        for (int i = 0; i < ndead; i++) {
            if (ops->destroy_buf) ops->destroy_buf(dead[i].buf, dead[i].mem);
        }
    }
    if (dead != dead_stack) free(dead);

    // After draining render translation and waiting for in-flight GPU work, sweep residual TexBackends whose
    // guest storage lies fully inside the unmapped range before plat_decommit releases the physical pages.
    if (ops->sweep_textures && (!ops->is_stopping || !ops->is_stopping())) {
        bool still_tex = ops->has_tex_in_range ? ops->has_tex_in_range(addr, size) : true;
        if (still_tex) {
            if (!flushed_all && ops->flush_render) ops->flush_render();
            ops->sweep_textures(addr, size);
        }
    }
    return ndead;
}

// ================================================================== vertex cache open-addressing table + O(1) LRU
#define VC_PAGE 4096ull
#define VC_TAB 8192u                  // entries (open addressing, power of two)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first

enum { VC_SLOT_EMPTY = 0, VC_SLOT_LIVE = 1, VC_SLOT_TOMB = 2 };

typedef struct {
    uint64_t lo, hi, used_seq;
    uint32_t gen, epoch;
    VkBuffer buf;
    VmaAllocation mem;
    uint16_t lru_prev, lru_next;  // 1-based slot indices (0 = none), so zero-init is valid empty state
    uint8_t state;                // VC_SLOT_EMPTY / VC_SLOT_LIVE / VC_SLOT_TOMB
    bool gpu;
} VcEnt;

typedef struct {
    VcEnt ents[VC_TAB];
    uint16_t lru_head;  // MRU 1-based slot index (0 = empty)
    uint16_t lru_tail;  // LRU 1-based slot index (0 = empty)
    uint32_t live;      // count of VC_SLOT_LIVE entries
    uint32_t tombs;     // count of VC_SLOT_TOMB entries
    uint64_t bytes;     // total cached bytes across LIVE entries
} VcTab;

static inline uint32_t vc_hash_slot(uint64_t lo, uint64_t hi) {
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    return (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1u);
}

static inline void vc_lru_unlink(VcTab *t, uint32_t slot) {
    uint16_t idx = (uint16_t)(slot + 1u);
    VcEnt *e = &t->ents[slot];
    if (e->lru_prev) t->ents[e->lru_prev - 1u].lru_next = e->lru_next;
    else if (t->lru_head == idx) t->lru_head = e->lru_next;
    if (e->lru_next) t->ents[e->lru_next - 1u].lru_prev = e->lru_prev;
    else if (t->lru_tail == idx) t->lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = 0;
}

static inline void vc_lru_push_head(VcTab *t, uint32_t slot) {
    uint16_t idx = (uint16_t)(slot + 1u);
    VcEnt *e = &t->ents[slot];
    e->lru_prev = 0;
    e->lru_next = t->lru_head;
    if (t->lru_head) t->ents[t->lru_head - 1u].lru_prev = idx;
    else t->lru_tail = idx;
    t->lru_head = idx;
}

static inline void vc_lru_touch(VcTab *t, uint32_t slot) {
    if (t->lru_head == (uint16_t)(slot + 1u)) return;
    vc_lru_unlink(t, slot);
    vc_lru_push_head(t, slot);
}

// Probe full open-addressing chain without breaking on tombstones:
// - If (lo, hi) is LIVE: sets *out_existing = slot and returns slot.
// - Otherwise: sets *out_existing = -1 and returns the first reusable TOMB or EMPTY slot (or -1 if none).
static inline int32_t vc_tab_probe(const VcTab *t, uint64_t lo, uint64_t hi, int32_t *out_existing) {
    uint32_t slot = vc_hash_slot(lo, hi);
    int32_t first_tomb = -1;
    for (uint32_t probe = 0; probe < VC_TAB; probe++, slot = (slot + 1u) & (VC_TAB - 1u)) {
        const VcEnt *c = &t->ents[slot];
        if (c->state == VC_SLOT_EMPTY) {
            *out_existing = -1;
            return first_tomb >= 0 ? first_tomb : (int32_t)slot;
        }
        if (c->state == VC_SLOT_LIVE) {
            if (c->lo == lo && c->hi == hi) {
                *out_existing = (int32_t)slot;
                return (int32_t)slot;
            }
        } else if (first_tomb < 0) {
            first_tomb = (int32_t)slot;
        }
    }
    *out_existing = -1;
    return first_tomb;
}

static inline VcEnt *vc_tab_insert(VcTab *t, uint32_t slot, uint64_t lo, uint64_t hi, VkBuffer buf, VmaAllocation mem) {
    VcEnt *e = &t->ents[slot];
    if (e->state == VC_SLOT_TOMB && t->tombs > 0) t->tombs--;
    memset(e, 0, sizeof *e);
    e->lo = lo;
    e->hi = hi;
    e->buf = buf;
    e->mem = mem;
    e->state = VC_SLOT_LIVE;
    t->live++;
    t->bytes += hi - lo;
    vc_lru_push_head(t, slot);
    return e;
}

// Remove a LIVE slot while preserving all probe chains via tombstones (and backward-trimming contiguous
// tombstones directly adjacent to an EMPTY slot).
static inline void vc_tab_remove(VcTab *t, uint32_t slot) {
    VcEnt *e = &t->ents[slot];
    if (e->state != VC_SLOT_LIVE) return;
    vc_lru_unlink(t, slot);
    uint64_t sz = e->hi - e->lo;
    t->bytes = t->bytes >= sz ? t->bytes - sz : 0;
    if (t->live > 0) t->live--;
    memset(e, 0, sizeof *e);
    if (t->ents[(slot + 1u) & (VC_TAB - 1u)].state == VC_SLOT_EMPTY) {
        uint32_t back = slot;
        t->ents[back].state = VC_SLOT_EMPTY;
        for (;;) {
            back = (back - 1u) & (VC_TAB - 1u);
            if (t->ents[back].state != VC_SLOT_TOMB) break;
            t->ents[back].state = VC_SLOT_EMPTY;
            if (t->tombs > 0) t->tombs--;
        }
    } else {
        e->state = VC_SLOT_TOMB;
        t->tombs++;
    }
}

// Pick the coldest entry with used_seq < pend in O(1) from the LRU tail.
static inline int32_t vc_lru_evict_candidate(const VcTab *t, uint64_t pend) {
    for (uint16_t cur = t->lru_tail; cur; cur = t->ents[cur - 1u].lru_prev) {
        uint32_t slot = (uint32_t)cur - 1u;
        if (t->ents[slot].used_seq < pend) return (int32_t)slot;
    }
    return -1;
}

// Rehash LIVE entries in place to eliminate tombstones while preserving exact MRU..LRU order.
// Caller MUST ensure vc_npend == 0 (no pending slot indices referencing vc_tab).
static inline bool vc_tab_compact(VcTab *t) {
    if (!t->tombs) return true;
    uint32_t n = t->live;
    if (!n) {
        memset(t, 0, sizeof *t);
        return true;
    }
    VcEnt *saved = malloc((size_t)n * sizeof *saved);
    if (!saved) return false;
    uint32_t k = 0;
    for (uint16_t cur = t->lru_tail; cur && k < n; cur = t->ents[cur - 1u].lru_prev) {
        saved[k++] = t->ents[cur - 1u];
    }
    memset(t, 0, sizeof *t);
    for (uint32_t i = 0; i < k; i++) {
        VcEnt src = saved[i];
        uint32_t slot = vc_hash_slot(src.lo, src.hi);
        while (t->ents[slot].state == VC_SLOT_LIVE) slot = (slot + 1u) & (VC_TAB - 1u);
        VcEnt *dst = &t->ents[slot];
        *dst = src;
        dst->lru_prev = dst->lru_next = 0;
        dst->state = VC_SLOT_LIVE;
        t->live++;
        t->bytes += dst->hi - dst->lo;
        vc_lru_push_head(t, slot);
    }
    free(saved);
    return true;
}

static inline void vc_tab_reset(VcTab *t) { memset(t, 0, sizeof *t); }
