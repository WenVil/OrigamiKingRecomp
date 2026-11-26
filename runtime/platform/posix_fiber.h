// Portable cooperative fiber fallback for POSIX hosts (Linux / macOS):
// each fiber runs on its own pthread taking turns under a shared per-fiber handoff.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>

#include "../platform.h"

typedef struct PosixFiber {
    pthread_t thr;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool is_root;
    bool active;
    bool exit_now;
    PlatFiberFn fn;
    void *arg;
} PosixFiber;

static __thread PosixFiber g_posix_root_fiber;
static __thread PosixFiber *g_posix_cur_fiber;

static void *posix_fiber_entry(void *p) {
    PosixFiber *f = (PosixFiber *)p;
    pthread_mutex_lock(&f->mu);
    while (!f->active && !f->exit_now) pthread_cond_wait(&f->cv, &f->mu);
    pthread_mutex_unlock(&f->mu);
    if (!f->exit_now) {
        g_posix_cur_fiber = f;
        f->fn(f->arg);
    }
    return NULL;
}

void *plat_fiber_convert_thread(void) {
    if (!g_posix_root_fiber.is_root) {
        g_posix_root_fiber.is_root = true;
        g_posix_root_fiber.active = true;
        pthread_mutex_init(&g_posix_root_fiber.mu, NULL);
        pthread_cond_init(&g_posix_root_fiber.cv, NULL);
        g_posix_cur_fiber = &g_posix_root_fiber;
    }
    return &g_posix_root_fiber;
}

void plat_fiber_unconvert_thread(void) {
    if (!g_posix_root_fiber.is_root) return;
    pthread_cond_destroy(&g_posix_root_fiber.cv);
    pthread_mutex_destroy(&g_posix_root_fiber.mu);
    g_posix_root_fiber.is_root = false;
    g_posix_cur_fiber = NULL;
}

void *plat_fiber_create(size_t reserve_bytes, PlatFiberFn fn, void *arg) {
    PosixFiber *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    pthread_mutex_init(&f->mu, NULL);
    pthread_cond_init(&f->cv, NULL);
    f->fn = fn;
    f->arg = arg;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, reserve_bytes ? reserve_bytes : (16u << 20));
    int rc = pthread_create(&f->thr, &attr, posix_fiber_entry, f);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        pthread_cond_destroy(&f->cv);
        pthread_mutex_destroy(&f->mu);
        free(f);
        return NULL;
    }
    return f;
}

void plat_fiber_switch(void *to_fiber) {
    PosixFiber *from = g_posix_cur_fiber ? g_posix_cur_fiber : &g_posix_root_fiber;
    PosixFiber *to = (PosixFiber *)to_fiber;
    if (!to || from == to) return;
    pthread_mutex_lock(&from->mu);
    from->active = false;
    pthread_mutex_unlock(&from->mu);

    pthread_mutex_lock(&to->mu);
    to->active = true;
    pthread_cond_signal(&to->cv);
    pthread_mutex_unlock(&to->mu);

    pthread_mutex_lock(&from->mu);
    while (!from->active && !from->exit_now) pthread_cond_wait(&from->cv, &from->mu);
    pthread_mutex_unlock(&from->mu);
    g_posix_cur_fiber = from;
}

void plat_fiber_delete(void *fiber) {
    PosixFiber *f = (PosixFiber *)fiber;
    if (!f || f->is_root || f == g_posix_cur_fiber) return;
    pthread_mutex_lock(&f->mu);
    f->exit_now = true;
    pthread_cond_signal(&f->cv);
    pthread_mutex_unlock(&f->mu);
    pthread_join(f->thr, NULL);
    pthread_cond_destroy(&f->cv);
    pthread_mutex_destroy(&f->mu);
    free(f);
}

bool plat_fiber_is_thread_root(void) {
    return !g_posix_cur_fiber || g_posix_cur_fiber->is_root;
}
