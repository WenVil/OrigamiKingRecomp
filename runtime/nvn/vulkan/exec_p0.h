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

// ================================================================== compute program open-addressing hash table
#define CS_TAB 2048u

typedef struct {
    uint64_t addr;
    void *cp;
} CsEnt;

static inline uint32_t cs_tab_hash(uint64_t addr) {
    uint64_t h = addr * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h ^ (h >> 32)) & (CS_TAB - 1u);
}

static inline void *cs_tab_lookup(const CsEnt *tab, uint32_t cap, uint64_t code_addr,
                                  uint32_t *out_empty_slot, bool *out_has_empty) {
    if (out_has_empty) *out_has_empty = false;
    if (!code_addr || !cap) return NULL;
    uint32_t mask = cap - 1u;
    uint32_t slot = cs_tab_hash(code_addr) & mask;
    for (uint32_t probe = 0; probe < cap; probe++, slot = (slot + 1u) & mask) {
        if (!tab[slot].addr) {
            if (out_empty_slot) *out_empty_slot = slot;
            if (out_has_empty) *out_has_empty = true;
            return NULL;
        }
        if (tab[slot].addr == code_addr) return tab[slot].cp;
    }
    return NULL;
}

static inline bool cs_tab_insert(CsEnt *tab, uint32_t cap, int *n_live, uint64_t code_addr, void *cp,
                                 uint32_t slot_hint, bool has_slot) {
    if (!code_addr || !has_slot || slot_hint >= cap) return false;
    tab[slot_hint].addr = code_addr;
    tab[slot_hint].cp = cp;
    if (n_live) (*n_live)++;
    return true;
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
    if (!inflight && !vimp_has_overlap(vimp, *nvimp, vimp_lock, addr, size)) return 0;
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

    if (!ndead) {
        if (dead != dead_stack) free(dead);
        return 0;
    }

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
            if (ops->flush_render) ops->flush_render();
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
    if (dead != dead_stack) free(dead);
    return ndead;
}
