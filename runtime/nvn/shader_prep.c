// Shader variant records, the recorder and first-visit counts (see shader_prep.h).
#include <ctype.h>
#include <dirent.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <zstd.h>

#include "nvn.h"
#include "../game_addresses.h"
#include "../paths.h"
#include "../platform.h"
#include "shader_prep.h"

uint64_t shader_code_hash(const uint8_t *code, size_t n) {  // FNV-1a, 64-bit
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= code[i]; h *= 0x100000001B3ull; }
    return h;
}

uint64_t shader_stage_hash(const struct NvnShaderStage *s) {
    if (!s->code_addr || !s->const_offset) return 0;
    return shader_code_hash((const uint8_t *)(uintptr_t)s->code_addr, (size_t)s->const_offset + s->const_size);
}

// ------------------------------------------------------------------ stale-program detector (shader_prep.h)
static uint32_t fp_len(const struct NvnShaderStage *s) { return s->const_offset ? s->const_offset + s->const_size : 0; }

static void fp_sample(const struct NvnShaderStage *s, uint32_t len, uint32_t w[4]) {
    const uint32_t *code = (const uint32_t *)(uintptr_t)s->code_addr;
    uint32_t n = len / 4;  // (len >= 4: checked by the caller)
    w[0] = code[n > 0x20 ? 0x20 : 0];  // the first instruction word (after the NVN header and the program header)
    w[1] = code[n / 3];
    w[2] = code[2 * (n / 3)];
    w[3] = code[n - 1];                // the last word of the constants
}

void shader_fp_check(ShaderFp *fp, const struct NvnShaderStage *s, const char *stage) {
    if (fp->state == 2) return;
    uint32_t len = fp_len(s), w[4];
    if (fp->state == 0) {
        if (!s->code_addr || len < 4) { fp->state = 2; return; }
        fp->hash = shader_stage_hash(s);
        fp->len = len;
        fp_sample(s, len, fp->w);
        fp->state = 1;
        return;
    }
    if (len == fp->len && s->code_addr) {
        fp_sample(s, len, w);
        if (!memcmp(w, fp->w, sizeof w)) return;
    }
    fp->state = 2;  // (reported once per fingerprint: no per-draw rehash after this)
    static _Atomic int logged;
    if (atomic_fetch_add(&logged, 1) < 16)
        LOG("[shader] stale program: code %" PRIx64 " was %016" PRIx64 " now %016" PRIx64 " (stage %s, %#x -> %#x bytes)\n",
            s->code_addr, fp->hash, s->code_addr && len ? shader_stage_hash(s) : 0, stage, fp->len, len);
}

uint8_t shader_topo_class(uint32_t mode) { return mode == 0 ? 0 : mode == 1 || mode == 3 ? 1 : 2; }

// ------------------------------------------------------------------ text form
// G vs=<hash> fs=<hash> f=<flags> a=<attrib,...> s=<stride/divisor,...> c=<format[:view],...> d=<depth> n=<samples>
//   m=<channel mask> b=<blend enables> B=<blend state of each target, 16 hex digits,...> k=<a2c> t=<topology> p=<fill>
// C cs=<hash> l=<x,y,z>
void shader_rec_format(const ShaderRec *r, char *out, size_t n) {
    size_t o = 0;
#define PUT(...) do { if (o < n) o += (size_t)snprintf(out + o, n - o, __VA_ARGS__); } while (0)
    if (r->kind == 'C') {
        PUT("C cs=%016" PRIx64 " l=%u,%u,%u", r->vs, r->local[0], r->local[1], r->local[2]);
        return;
    }
    PUT("G vs=%016" PRIx64 " fs=%016" PRIx64 " f=%x a=", r->vs, r->fs, r->flags);
    for (int i = 0; i < r->nattrib; i++) PUT("%s%x", i ? "," : "", r->attrib[i]);
    PUT(" s=");
    for (int i = 0; i < r->nstream; i++) PUT("%s%x/%x", i ? "," : "", r->stream[i][0], r->stream[i][1]);
    PUT(" c=");
    for (int i = 0; i < r->ncolor; i++) {
        PUT("%s%x", i ? "," : "", r->color[i]);
        if (r->cview[i]) PUT(":%x", r->cview[i]);
    }
    PUT(" d=%x n=%u m=%x b=%x B=", r->depth, r->samples, r->channel_mask, r->blend_on);
    bool first = true;
    for (int i = 0; i < 8; i++) {
        if (!((r->blend_on >> i) & 1)) continue;
        PUT("%s", first ? "" : ",");
        first = false;
        for (int k = 0; k < 8; k++) PUT("%02x", r->blend[i][k]);
    }
    PUT(" k=%u t=%u p=%u", r->a2c, r->topo, r->poly_fill);
#undef PUT
}

static const char *field(const char *line, const char *name) {  // value after " name=" (or at the start)
    size_t l = strlen(name);
    for (const char *p = line; (p = strstr(p, name)); p++)
        if ((p == line || p[-1] == ' ') && p[l] == '=') return p + l + 1;
    return NULL;
}

static int hex_list(const char *p, uint32_t *out, int max) {  // "a,b,c" (hex) up to a space / the end
    int n = 0;
    while (p && *p && *p != ' ' && *p != '\n' && *p != '\r' && n < max) {
        char *e;
        out[n++] = (uint32_t)strtoul(p, &e, 16);
        if (e == p) return -1;
        p = *e == ',' ? e + 1 : e;
    }
    return n;
}

bool shader_rec_parse(const char *line, ShaderRec *r) {
    memset(r, 0, sizeof *r);
    while (*line == ' ' || *line == '\t') line++;
    if (line[0] != 'G' && line[0] != 'C') return false;
    r->kind = line[0];
    const char *v;
    if (r->kind == 'C') {
        if (!(v = field(line, "cs"))) return false;
        r->vs = strtoull(v, NULL, 16);
        if (!(v = field(line, "l"))) return false;
        for (int i = 0; i < 3; i++) {  // (decimal)
            char *e;
            r->local[i] = (uint32_t)strtoul(v, &e, 10);
            if (e == v) return false;
            v = *e == ',' ? e + 1 : e;
        }
        return r->vs != 0;
    }
    if (!(v = field(line, "vs"))) return false;
    r->vs = strtoull(v, NULL, 16);
    if (!(v = field(line, "fs"))) return false;
    r->fs = strtoull(v, NULL, 16);
    if ((v = field(line, "f"))) r->flags = (uint8_t)strtoul(v, NULL, 16);
    int n = (v = field(line, "a")) ? hex_list(v, r->attrib, 16) : 0;
    if (n < 0) return false;
    r->nattrib = (uint8_t)n;
    if ((v = field(line, "s"))) {
        while (*v && *v != ' ' && r->nstream < 16) {
            char *e;
            r->stream[r->nstream][0] = (uint32_t)strtoul(v, &e, 16);
            if (*e != '/') return false;
            r->stream[r->nstream][1] = (uint32_t)strtoul(e + 1, &e, 16);
            r->nstream++;
            v = *e == ',' ? e + 1 : e;
        }
    }
    if ((v = field(line, "c"))) {
        while (*v && *v != ' ' && r->ncolor < 8) {
            char *e;
            r->color[r->ncolor] = (uint32_t)strtoul(v, &e, 16);
            if (*e == ':') r->cview[r->ncolor] = (uint32_t)strtoul(e + 1, &e, 16);
            r->ncolor++;
            v = *e == ',' ? e + 1 : e;
        }
    }
    if ((v = field(line, "d"))) r->depth = (uint32_t)strtoul(v, NULL, 16);
    r->samples = (v = field(line, "n")) ? (uint32_t)strtoul(v, NULL, 16) : 1;
    if (!r->samples) r->samples = 1;
    if ((v = field(line, "m"))) r->channel_mask = (uint32_t)strtoul(v, NULL, 16);
    if ((v = field(line, "b"))) r->blend_on = (uint8_t)strtoul(v, NULL, 16);
    if ((v = field(line, "B"))) {
        for (int i = 0; i < 8; i++) {
            if (!((r->blend_on >> i) & 1)) continue;
            for (int k = 0; k < 8; k++) {
                unsigned b;
                if (sscanf(v, "%2x", &b) != 1) return false;
                r->blend[i][k] = (uint8_t)b;
                v += 2;
            }
            if (*v == ',') v++;
        }
    }
    if ((v = field(line, "k"))) r->a2c = (uint8_t)strtoul(v, NULL, 16);
    r->topo = (v = field(line, "t")) ? (uint8_t)strtoul(v, NULL, 16) : 2;
    r->poly_fill = (v = field(line, "p")) ? (uint8_t)strtoul(v, NULL, 16) : 1;
    return r->vs && r->fs;
}

// ------------------------------------------------------------------ recorder (LARECOMP_RECORD_KEYS)
static pthread_mutex_t rec_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *rec_seen;  // line hashes (open addressing, 0 = empty)
static size_t rec_cap, rec_n;

static bool seen_add(uint64_t h) {  // false: already there
    if (!h) h = 1;
    if (rec_n * 2 >= rec_cap) {
        size_t cap = rec_cap ? rec_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < rec_cap; i++)
            if (rec_seen[i]) {
                size_t j = rec_seen[i] & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = rec_seen[i];
            }
        free(rec_seen);
        rec_seen = t, rec_cap = cap;
    }
    size_t j = h & (rec_cap - 1);
    while (rec_seen[j]) {
        if (rec_seen[j] == h) return false;
        j = (j + 1) & (rec_cap - 1);
    }
    rec_seen[j] = h;
    rec_n++;
    return true;
}

static const char *rec_path(void) {
    static const char *p;
    static int done;
    if (!done) { p = getenv("LARECOMP_RECORD_KEYS"); if (p && !*p) p = NULL; done = 1; }
    return p;
}

bool shader_rec_recording(void) { return rec_path() != NULL || shader_seen_on(); }

void shader_rec_note(const ShaderRec *r) {
    shader_seen_note(r);  // (the player's own list: queued, written off this thread)
    const char *path = rec_path();
    if (!path) return;
    char line[2048];
    shader_rec_format(r, line, sizeof line);
    pthread_mutex_lock(&rec_lock);
    static bool loaded;
    if (!loaded) {  // (an earlier run's records: appended to, never repeated)
        loaded = true;
        FILE *f = fopen(path, "r");
        char l[2048];
        while (f && fgets(l, sizeof l, f)) {
            l[strcspn(l, "\r\n")] = 0;
            if (l[0] == 'G' || l[0] == 'C') seen_add(shader_code_hash((const uint8_t *)l, strlen(l)));
        }
        if (f) fclose(f);
    }
    if (seen_add(shader_code_hash((const uint8_t *)line, strlen(line)))) {
        FILE *f = fopen(path, "a");
        if (f) { fprintf(f, "%s\n", line); fclose(f); }
    }
    pthread_mutex_unlock(&rec_lock);
}

// ------------------------------------------------------------------ first visits
// (once per program / pipeline / compute shader for the process: a reboot into another seed builds them again, from
// the system's shader caches)
void shader_first_visit(const char *what, uint64_t a, uint64_t b, uint64_t id) {
    static _Atomic int n;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t *seen;
    static size_t cap, cnt;
    uint64_t h = id ^ (uint64_t)(uint8_t)what[1] << 56;
    if (!h) h = 1;
    pthread_mutex_lock(&lock);
    if (cnt * 2 >= cap) {
        size_t nc = cap ? cap * 2 : 1024;
        uint64_t *t = calloc(nc, sizeof *t);
        for (size_t i = 0; i < cap; i++)
            if (seen[i]) {
                size_t j = seen[i] & (nc - 1);
                while (t[j]) j = (j + 1) & (nc - 1);
                t[j] = seen[i];
            }
        free(seen);
        seen = t, cap = nc;
    }
    size_t j = h & (cap - 1);
    while (seen[j] && seen[j] != h) j = (j + 1) & (cap - 1);
    bool fresh = !seen[j];
    if (fresh) seen[j] = h, cnt++;
    pthread_mutex_unlock(&lock);
    if (!fresh) return;
    int k = ++n;
    if (b) LOG("[shader] first visit %d: %s %016" PRIx64 " %016" PRIx64 "\n", k, what, a, b);
    else LOG("[shader] first visit %d: %s %016" PRIx64 "\n", k, what, a);
}

// ------------------------------------------------------------------ index of the game files' shaders
// Every shader in the player's game files, by code hash: the BNSH containers (nn::gfx shader files) in the shader
// archives (*.bfsha), the effects (*.ptcl) and the UI archives (*.arc). Only locations are kept (file, offset).
typedef struct { uint64_t hash; uint32_t file, off, size, const_offset, const_size; } IdxEnt;
static IdxEnt *idx_tab;
static size_t idx_cap, idx_n;
typedef struct { uint64_t hash; uint32_t local[3]; } IdxCs;
static IdxCs *idx_cs;
static size_t idx_cs_n, idx_cs_cap;
typedef struct { char *path; uint8_t *mem; size_t mem_sz; bool is_zst; } IdxSrc;  // a game file, or (main NSO) memory
static IdxSrc *idx_files;
static int idx_nfiles, idx_zst_files;
static _Atomic bool g_prep_active, g_prep_show_ui, g_prep_indexing, g_prep_saving;
static _Atomic int g_prep_done, g_prep_total;
static _Atomic uint32_t g_prep_ui_frames;
static volatile int g_prep_cancel;

static void idx_cs_add(uint64_t h, uint32_t l0, uint32_t l1, uint32_t l2) {
    if (!h) return;
    if (!l0) l0 = 1;
    if (!l1) l1 = 1;
    if (!l2) l2 = 1;
    for (size_t i = 0; i < idx_cs_n; i++)
        if (idx_cs[i].hash == h && idx_cs[i].local[0] == l0 && idx_cs[i].local[1] == l1 && idx_cs[i].local[2] == l2)
            return;
    if (idx_cs_n == idx_cs_cap) {
        size_t cap = idx_cs_cap ? idx_cs_cap * 2 : 512;
        IdxCs *t = realloc(idx_cs, cap * sizeof *t);
        if (!t) return;
        idx_cs = t;
        idx_cs_cap = cap;
    }
    idx_cs[idx_cs_n++] = (IdxCs){h, {l0, l1, l2}};
}

void shader_prep_ui_state(ShaderPrepUiState *out) {
    if (!out) return;
    out->active = atomic_load_explicit(&g_prep_active, memory_order_acquire);
    out->show_ui = atomic_load_explicit(&g_prep_show_ui, memory_order_acquire);
    out->indexing = atomic_load_explicit(&g_prep_indexing, memory_order_acquire);
    out->saving = atomic_load_explicit(&g_prep_saving, memory_order_acquire);
    out->done = atomic_load_explicit(&g_prep_done, memory_order_relaxed);
    out->total = atomic_load_explicit(&g_prep_total, memory_order_relaxed);
}
void shader_prep_ui_note_frame(void) {
    atomic_fetch_add_explicit(&g_prep_ui_frames, 1, memory_order_relaxed);
}
bool shader_prep_ui_active(void) {
    return atomic_load_explicit(&g_prep_active, memory_order_acquire) &&
           atomic_load_explicit(&g_prep_show_ui, memory_order_acquire);
}
bool shader_prep_is_active(void) {
    return atomic_load_explicit(&g_prep_active, memory_order_acquire);
}
void shader_prep_request_cancel(void) {
    g_prep_cancel = 1;
}

static void idx_add(uint64_t h, uint32_t file, uint32_t off, uint32_t size, uint32_t coff, uint32_t csize) {
    if (!h) return;
    if (idx_n * 2 >= idx_cap) {
        size_t cap = idx_cap ? idx_cap * 2 : 16384;
        IdxEnt *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < idx_cap; i++)
            if (idx_tab[i].hash) {
                size_t j = idx_tab[i].hash & (cap - 1);
                while (t[j].hash) j = (j + 1) & (cap - 1);
                t[j] = idx_tab[i];
            }
        free(idx_tab);
        idx_tab = t, idx_cap = cap;
    }
    size_t j = h & (idx_cap - 1);
    while (idx_tab[j].hash) {
        if (idx_tab[j].hash == h) return;
        j = (j + 1) & (idx_cap - 1);
    }
    idx_tab[j] = (IdxEnt){h, file, off, size, coff, csize};
    idx_n++;
}

static const IdxEnt *idx_find(uint64_t h) {
    if (!idx_cap || !h) return NULL;
    for (size_t j = h & (idx_cap - 1); idx_tab[j].hash; j = (j + 1) & (idx_cap - 1))
        if (idx_tab[j].hash == h) return &idx_tab[j];
    return NULL;
}

static uint32_t rd32(const uint8_t *d, size_t o) { uint32_t v; memcpy(&v, d + o, 4); return v; }
static uint64_t rd64(const uint8_t *d, size_t o) { uint64_t v; memcpy(&v, d + o, 8); return v; }

// Code offsets seen in the current file
static uint64_t *off_tab;
static size_t off_cap, off_n;
static void off_reset(void) { if (off_tab) memset(off_tab, 0, off_cap * sizeof *off_tab); off_n = 0; }
static bool off_add(uint64_t o) {  // false: seen
    o++;  // (0 = empty)
    if (off_n * 2 >= off_cap) {
        size_t cap = off_cap ? off_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < off_cap; i++)
            if (off_tab[i]) {
                size_t j = (off_tab[i] * 0x9E3779B97F4A7C15ull >> 20) & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = off_tab[i];
            }
        free(off_tab);
        off_tab = t, off_cap = cap;
    }
    size_t j = (o * 0x9E3779B97F4A7C15ull >> 20) & (off_cap - 1);
    while (off_tab[j]) {
        if (off_tab[j] == o) return false;
        j = (j + 1) & (off_cap - 1);
    }
    off_tab[j] = o;
    off_n++;
    return true;
}

// One BNSH container at d[b..]: its shader programs' stage codes. Every offset is checked against the container.
static void idx_bnsh(const uint8_t *d, size_t n, size_t b, uint32_t file) {
    if (b + 0x20 > n || memcmp(d + b + 0xC, "\xff\xfe", 2)) return;
    size_t fsz = rd32(d, b + 0x1C), first;
    if (fsz < 0x40 || b + fsz > n) return;
    first = (size_t)d[b + 0x16] | (size_t)d[b + 0x17] << 8;
    if (first + 0x28 > fsz || memcmp(d + b + first, "grsc", 4)) return;
    size_t c = first + 0x10;                      // container data: variation count +0xC, variations +0x10
    uint32_t nvar = rd32(d, b + c + 0xC);
    uint64_t pvar = rd64(d, b + c + 0x10);
    if (pvar >= fsz || nvar > (fsz - pvar) / 0x40) return;
    for (uint32_t v = 0; v < nvar; v++) {
        uint64_t pbin = rd64(d, b + pvar + (uint64_t)v * 0x40 + 0x10);  // variation: binary program
        if (!pbin || pbin + 0x38 > fsz) continue;
        for (int s = 0; s < 6; s++) {                                     // program: stage codes +8 (VS..CS)
            uint64_t pc = rd64(d, b + pbin + 8 + 8 * (uint64_t)s);
            if (!pc || pc + 0x20 > fsz) continue;
            uint64_t pctl = rd64(d, b + pc + 8), pcode = rd64(d, b + pc + 0x10);
            uint32_t csz = rd32(d, b + pc + 0x18);
            if (pctl + 0x750 > fsz || pcode >= fsz || csz > fsz - pcode) continue;
            uint32_t coff = rd32(d, b + pctl + 0x700), cs = rd32(d, b + pctl + 0x6FC);
            if (!coff || coff > csz || cs > csz - coff) continue;
            uint32_t len = coff + cs;
            uint64_t sh = shader_code_hash(d + b + pcode, len);
            if (s == 5) {
                uint32_t l0 = 1, l1 = 1, l2 = 1;
                if (pctl + 0x754 <= fsz && b + pctl + 0x754 <= n) {
                    l0 = rd32(d, b + pctl + 0x748); if (!l0) l0 = 1;
                    l1 = rd32(d, b + pctl + 0x74C); if (!l1) l1 = 1;
                    l2 = rd32(d, b + pctl + 0x750); if (!l2) l2 = 1;
                }
                idx_cs_add(sh, l0, l1, l2);
            }
            if (!off_add(b + pcode)) continue;  // (variations share code: hash each once)
            idx_add(sh, file, (uint32_t)(b + pcode), len, coff, cs);
        }
    }
}

static bool has_suffix_icase(const char *s, const char *suf) {
    size_t sl = strlen(s), tl = strlen(suf);
    if (sl < tl) return false;
    s += sl - tl;
    for (size_t i = 0; i < tl; i++)
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)suf[i])) return false;
    return true;
}

static uint8_t *zst_decompress_file(const char *path, size_t *out_len) {
    *out_len = 0;
    FILE *f = plat_fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (128L << 20)) { fclose(f); return NULL; }
    uint8_t *src = malloc((size_t)n);
    if (!src || fread(src, 1, (size_t)n, f) != (size_t)n) { free(src); fclose(f); return NULL; }
    fclose(f);

    unsigned long long fsz = ZSTD_getFrameContentSize(src, (size_t)n);
    size_t cap = (fsz != ZSTD_CONTENTSIZE_UNKNOWN && fsz != ZSTD_CONTENTSIZE_ERROR && fsz > 0 && fsz <= (256ull << 20))
                     ? (size_t)fsz
                     : ((size_t)n * 4 < (1u << 20) ? (1u << 20) : (size_t)n * 4);
    if (cap > (256u << 20)) cap = 256u << 20;
    uint8_t *dst = malloc(cap);
    ZSTD_DStream *ds = ZSTD_createDStream();
    if (!dst || !ds) { free(src); free(dst); if (ds) ZSTD_freeDStream(ds); return NULL; }
    ZSTD_initDStream(ds);

    ZSTD_inBuffer in = {src, (size_t)n, 0};
    ZSTD_outBuffer out = {dst, cap, 0};
    bool ok = true;
    while (in.pos < in.size) {
        if (out.pos == out.size) {
            if (cap >= (256u << 20)) { ok = false; break; }
            size_t ncap = cap <= (128u << 20) ? cap * 2 : (256u << 20);
            uint8_t *nd = realloc(dst, ncap);
            if (!nd) { ok = false; break; }
            dst = nd;
            cap = ncap;
            out.dst = dst;
            out.size = cap;
        }
        size_t r = ZSTD_decompressStream(ds, &out, &in);
        if (ZSTD_isError(r)) { ok = false; break; }
    }
    ZSTD_freeDStream(ds);
    free(src);
    if (!ok || !out.pos) { free(dst); return NULL; }
    *out_len = out.pos;
    return dst;
}

static void idx_file(const char *path, bool is_zst) {
    uint8_t *d = NULL;
    size_t sz = 0;
    if (is_zst) {
        d = zst_decompress_file(path, &sz);
    } else {
        FILE *f = plat_fopen(path, "rb");
        if (!f) return;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        d = n > 0 && n < 0x7FFFFFFF ? malloc((size_t)n) : NULL;
        if (d && fread(d, 1, (size_t)n, f) == (size_t)n) sz = (size_t)n;
        else { free(d); d = NULL; }
        fclose(f);
    }
    if (d && sz >= 0x20) {
        uint32_t file = (uint32_t)idx_nfiles;
        bool any = false;
        off_reset();
        for (size_t i = 0; i + 8 <= sz; i += 8)  // (containers are aligned)
            if (!memcmp(d + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(d, sz, i, file); }
        if (any) {
            idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
            idx_files[idx_nfiles++] = (IdxSrc){strdup(path), NULL, 0, is_zst};
            if (is_zst) idx_zst_files++;
        }
    }
    free(d);
}

// The main module (exefs/main, an NSO) holds a few shaders of its own in its data (LZ4-compressed in the file): its
// read-only and read-write data segments are kept decompressed for the run when they have any
size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);
static void idx_nso(const char *path) {
    FILE *f = plat_fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = n > 0x100 && n < 0x7FFFFFFF ? malloc((size_t)n) : NULL;
    if (raw && fread(raw, 1, (size_t)n, f) == (size_t)n && !memcmp(raw, "NSO0", 4)) {
        uint32_t flags = rd32(raw, 0xC);
        for (int sg = 1; sg < 3; sg++) {  // header: segment {file offset, memory offset, size} at 0x10 + 16 * i,
            uint32_t foff = rd32(raw, 0x10 + 16 * sg), size = rd32(raw, 0x18 + 16 * sg), csize = rd32(raw, 0x60 + 4 * sg);
            uint8_t *seg = size && size < (256u << 20) ? malloc(size) : NULL;  // file sizes at 0x60 + 4 * i
            bool ok = seg && (uint64_t)foff + csize <= (uint64_t)n;
            if (ok && (flags & (1u << sg))) ok = rt_lz4_decompress(raw + foff, csize, seg, size) == size;
            else if (ok) ok = csize >= size, memcpy(seg, raw + foff, ok ? size : 0);
            bool any = false;
            uint32_t file = (uint32_t)idx_nfiles;
            off_reset();
            for (size_t i = 0; ok && i + 8 <= size; i += 8)
                if (!memcmp(seg + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(seg, size, i, file); }
            if (any) {
                idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
                idx_files[idx_nfiles++] = (IdxSrc){NULL, seg, size, false};
            } else free(seg);
        }
    }
    free(raw);
    fclose(f);
}

static void idx_dir(const char *dir, int depth) {
    if (g_prep_cancel) return;
    PlatDir *dd = depth < 8 ? plat_opendir(dir) : NULL;
    if (!dd) return;
    char ename[512];
    bool is_d = false;
    while (!g_prep_cancel && plat_readdir(dd, ename, sizeof ename, &is_d, NULL)) {
        if (ename[0] == '.') continue;
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, ename);
        if (!is_d && (has_suffix_icase(ename, ".bfsha.zst") || has_suffix_icase(ename, ".ptcl.zst") ||
                      has_suffix_icase(ename, ".arc.zst")))
            idx_file(p, true);
        else if (!is_d && (has_suffix_icase(ename, ".bfsha") || has_suffix_icase(ename, ".ptcl") ||
                           has_suffix_icase(ename, ".arc")))
            idx_file(p, false);
        else if (is_d) idx_dir(p, depth + 1);
    }
    plat_closedir(dd);
}

// The shader's code (+ its constants), read from the game files; NULL: not there
static uint8_t *blob_read(const IdxEnt *e, ShaderBlob *b, FILE **files) {
    IdxSrc *src = &idx_files[e->file];
    if (src->is_zst && !src->mem && src->path)
        src->mem = zst_decompress_file(src->path, &src->mem_sz);
    uint8_t *d = calloc(1, (size_t)e->size + 0x100);  // (zero padding past the constants)
    if (!d) return NULL;
    if (src->mem) {
        if ((uint64_t)e->off + e->size > src->mem_sz) { free(d); return NULL; }
        memcpy(d, src->mem + e->off, e->size);
    } else {
        FILE **f = &files[e->file];
        if (!*f && !(*f = plat_fopen(src->path, "rb"))) { free(d); return NULL; }
        if (fseek(*f, (long)e->off, SEEK_SET) || fread(d, 1, e->size, *f) != e->size) { free(d); return NULL; }
    }
    *b = (ShaderBlob){d, e->size, NULL, e->const_offset, e->const_size};
    return d;
}

// ------------------------------------------------------------------ cache tags
#ifndef SHADER_TRANSLATOR_ID
#define SHADER_TRANSLATOR_ID "dev"
#endif
const char *larecomp_version(void);  // runtime/ui/launcher.mm

void shader_cache_tag(char *out, size_t n, const char *gpu) {
    snprintf(out, n, "%s translator %s cache %d | %s", larecomp_version(), SHADER_TRANSLATOR_ID, SHADER_CACHE_VERSION, gpu);
}

bool shader_cache_tag_ok(const char *tag_path, const char *tag) {
    FILE *f = fopen(tag_path, "rb");
    if (!f) return false;
    char have[1024];
    size_t got = fread(have, 1, sizeof have - 1, f);
    fclose(f);
    have[got] = 0;
    return !strcmp(have, tag);
}

bool shader_cache_write(const char *path, const void *data, size_t n) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    mkdir("cache", 0755);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    ok &= fclose(f) == 0;
    if (ok) {
#ifdef _WIN32
        remove(path);  // (rename doesn't replace on Windows; a crash here loses the cache, never corrupts it)
#endif
        ok = rename(tmp, path) == 0;
    }
    if (!ok) remove(tmp);
    return ok;
}

void shader_cache_tag_write(const char *tag_path, const char *tag) { shader_cache_write(tag_path, tag, strlen(tag)); }

// ------------------------------------------------------------------ the run
static const char shipped_list[] =
#include "shader_variants.inc"
    ;

const char *shader_prep_shipped_list(void) {
    return shipped_list;
}

// The game files' shaders as one id (order-independent): another game version has another
static uint64_t idx_game_id(void) {
    uint64_t g = idx_n;
    for (size_t i = 0; i < idx_cap; i++)
        if (idx_tab[i].hash) g += (idx_tab[i].hash ^ (idx_tab[i].hash >> 31)) * 0x9E3779B97F4A7C15ull;
    return g ? g : 1;
}

static double ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static bool prep_run_locked(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel);
bool shader_prep_run(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;  // (one run at a time: the index, the translator)
    pthread_mutex_lock(&one);
    bool ok = prep_run_locked(romfs, progress, cancel);
    pthread_mutex_unlock(&one);
    return ok;
}

typedef struct { ShaderRec r; uint8_t own; } PrepRecItem;

static bool prep_run_locked(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel) {
    double t0 = ms_now();
    char *list = NULL;
    if (getenv("LARECOMP_SHADER_LIST")) {
        FILE *f = plat_fopen(getenv("LARECOMP_SHADER_LIST"), "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            list = calloc(1, (size_t)(n > 0 ? n : 0) + 1);
            if (n > 0 && fread(list, 1, (size_t)n, f) != (size_t)n) list[0] = 0;
            fclose(f);
        }
    } else {
        list = strdup(shipped_list);
    }
    uint64_t seen_game;
    char *seen = shader_seen_read(&seen_game);  // (the player's own list: after the shipped one)
    if (!list) list = strdup("");
    if (!renderer_prepare_begin()) { free(list); free(seen); LOG("[shader] preparation: no GPU device yet\n"); return false; }

    bool warm_cache = renderer_pipeline_cache_warm();
    bool can_ui = !getenv("LARECOMP_HIDDEN");
    bool shown_ui = !warm_cache && can_ui;
    atomic_store_explicit(&g_prep_done, 0, memory_order_relaxed);
    atomic_store_explicit(&g_prep_total, 0, memory_order_relaxed);
    atomic_store_explicit(&g_prep_ui_frames, 0, memory_order_relaxed);
    atomic_store_explicit(&g_prep_indexing, true, memory_order_release);
    atomic_store_explicit(&g_prep_saving, false, memory_order_release);
    atomic_store_explicit(&g_prep_show_ui, shown_ui, memory_order_release);
    atomic_store_explicit(&g_prep_active, true, memory_order_release);
    if (shown_ui)
        LOG("[shader-prep] cold pipeline cache detected: displaying startup shader compilation UI\n");

    if (!idx_n) {
        idx_dir(romfs, 0);
        if (!(cancel && *cancel)) {
            char parent[1100], exefs[1100], main_nso[1200];  // (<game files>/exefs/main, next to romfs/)
            snprintf(parent, sizeof parent, "%s/..", romfs);
            if (!rt_find_subdir_icase(parent, "exefs", exefs, sizeof exefs))
                snprintf(exefs, sizeof exefs, "%s/exefs", parent);
            snprintf(main_nso, sizeof main_nso, "%s/main", exefs);
            idx_nso(main_nso);
        }
    }
    double t_idx = ms_now() - t0;
    if (!idx_n && !*list && (!seen || !*seen)) {
        free(list);
        free(seen);
        atomic_store_explicit(&g_prep_indexing, false, memory_order_release);
        atomic_store_explicit(&g_prep_show_ui, false, memory_order_release);
        atomic_store_explicit(&g_prep_active, false, memory_order_release);
        if (progress) progress(1, 1);
        return true;
    }
    if (idx_n && !(cancel && *cancel)) {  // (only prune stale entries when updating from another known game id; stamp header if missing)
        uint64_t game = idx_game_id();
        char *keep = NULL;
        if (seen && seen_game != 0 && seen_game != game) {
            size_t n = 0;
            keep = calloc(1, strlen(seen) + 1);
            for (char *line = seen, *next; *line; line = next) {
                next = strchr(line, '\n');
                size_t l = next ? (size_t)(next - line) : strlen(line);
                next = next ? next + 1 : line + l;
                char one[2048];
                ShaderRec r;
                if (l >= sizeof one) continue;
                memcpy(one, line, l), one[l] = 0;
                if (!shader_rec_parse(one, &r) || !idx_find(r.vs) || (r.kind == 'G' && !idx_find(r.fs))) continue;
                memcpy(keep + n, line, l), n += l, keep[n++] = '\n';
            }
            free(seen);
            seen = strdup(keep);
        } else if (seen && seen_game == 0) {
            keep = strdup(seen);
        }
        shader_seen_prep_done(game, keep);
        free(keep);
    }

    // Collect shipped + deduplicated player-seen records + all remaining unique Compute shaders up front
    // so the startup blocking progress bar covers every graphics variant and every Compute shader in the game.
    size_t recs_n = 0, recs_cap = 1536;
    PrepRecItem *recs = malloc(recs_cap * sizeof *recs);
    bool custom_list = getenv("LARECOMP_SHADER_LIST") != NULL;
    for (int own = 0; own < 2 && recs; own++) {
        for (char *line = own ? seen : list, *next; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = 0;
            else next = line + strlen(line);
            size_t len = strlen(line);
            while (len && (line[len - 1] == '\r' || line[len - 1] == ' ')) line[--len] = 0;
            if (!len || (line[0] != 'G' && line[0] != 'C')) continue;
            if (own && !custom_list && shader_seen_shipped(line)) continue;
            ShaderRec r;
            if (!shader_rec_parse(line, &r)) continue;
            if (recs_n == recs_cap) {
                recs_cap *= 2;
                PrepRecItem *nr = realloc(recs, recs_cap * sizeof *recs);
                if (!nr) break;
                recs = nr;
            }
            recs[recs_n++] = (PrepRecItem){r, (uint8_t)own};
        }
    }
    size_t list_recs_n = recs_n;
    for (size_t i = 0; i < idx_cs_n && recs; i++) {
        bool already = false;
        for (size_t j = 0; j < list_recs_n; j++) {
            if (recs[j].r.kind == 'C' && recs[j].r.vs == idx_cs[i].hash &&
                recs[j].r.local[0] == idx_cs[i].local[0] &&
                recs[j].r.local[1] == idx_cs[i].local[1] &&
                recs[j].r.local[2] == idx_cs[i].local[2]) {
                already = true;
                break;
            }
        }
        if (already) continue;
        if (recs_n == recs_cap) {
            recs_cap *= 2;
            PrepRecItem *nr = realloc(recs, recs_cap * sizeof *recs);
            if (!nr) break;
            recs = nr;
        }
        ShaderRec cr = {.kind = 'C', .vs = idx_cs[i].hash,
                        .local = {idx_cs[i].local[0], idx_cs[i].local[1], idx_cs[i].local[2]}};
        recs[recs_n++] = (PrepRecItem){cr, 2};
    }

    int total = (int)recs_n;
    atomic_store_explicit(&g_prep_total, total, memory_order_relaxed);
    atomic_store_explicit(&g_prep_indexing, false, memory_order_release);
    if (progress) progress(0, total > 0 ? total : 1);

    FILE **files = calloc((size_t)idx_nfiles + 1, sizeof *files);
    int sync_done = 0, prepared = 0, missing = 0, failed = 0, prepared_seen = 0, prepared_cs = 0;
    for (size_t i = 0; i < recs_n && !(cancel && *cancel); i++) {
        const ShaderRec *r = &recs[i].r;
        const IdxEnt *ev = idx_find(r->vs), *ef = r->kind == 'G' ? idx_find(r->fs) : NULL;
        ShaderBlob bv = {0}, bf = {0};
        uint8_t *dv = ev ? blob_read(ev, &bv, files) : NULL, *df = ef ? blob_read(ef, &bf, files) : NULL;
        if (!dv || (r->kind == 'G' && !df)) {
            missing++;
            sync_done++;
        } else if (renderer_prepare(r, &bv, r->kind == 'G' ? &bf : NULL)) {
            if (recs[i].own == 0) prepared++;
            else if (recs[i].own == 1) prepared_seen++;
            else prepared_cs++;
        } else {
            failed++;
            sync_done++;
        }
        free(dv);
        free(df);
        int cur_done = sync_done + renderer_prepare_done();
        if (cur_done > total) cur_done = total;
        atomic_store_explicit(&g_prep_done, cur_done, memory_order_relaxed);
        if (!shown_ui && can_ui && renderer_prepare_cold_misses() > 0 && (ms_now() - t0) >= 300.0) {
            shown_ui = true;
            atomic_store_explicit(&g_prep_show_ui, true, memory_order_release);
            LOG("[shader-prep] cold shader builds detected (>300ms): displaying startup shader compilation UI\n");
        }
        if (progress && (((int)i + 1) & 7) == 0) progress(cur_done, total > 0 ? total : 1);
    }

    // Strictly wait for all startup shader builds to finish before returning to game init & audio.
    while (!(cancel && *cancel) && renderer_prepare_pending() > 0) {
        int cur_done = sync_done + renderer_prepare_done();
        if (cur_done > total) cur_done = total;
        atomic_store_explicit(&g_prep_done, cur_done, memory_order_relaxed);
        if (!shown_ui && can_ui && renderer_prepare_cold_misses() > 0 && (ms_now() - t0) >= 300.0) {
            shown_ui = true;
            atomic_store_explicit(&g_prep_show_ui, true, memory_order_release);
            LOG("[shader-prep] cold shader builds detected (>300ms): displaying startup shader compilation UI\n");
        }
        if (progress) progress(cur_done, total > 0 ? total : 1);
        struct timespec ts = {0, 5000000};
        nanosleep(&ts, NULL);
    }

    int bg_pending = renderer_prepare_pending();
    if (!(cancel && *cancel)) {
        atomic_store_explicit(&g_prep_done, total, memory_order_relaxed);
        atomic_store_explicit(&g_prep_saving, true, memory_order_release);
        renderer_prepare_end();
    }
    atomic_store_explicit(&g_prep_saving, false, memory_order_release);
    atomic_store_explicit(&g_prep_show_ui, false, memory_order_release);
    atomic_store_explicit(&g_prep_active, false, memory_order_release);
    if (progress) progress(total > 0 ? total : 1, total > 0 ? total : 1);

    for (int i = 0; i < idx_nfiles; i++) {
        if (files[i]) fclose(files[i]);
        if (idx_files[i].is_zst && idx_files[i].mem) {
            free(idx_files[i].mem);
            idx_files[i].mem = NULL;
            idx_files[i].mem_sz = 0;
        }
    }
    free(recs);
    free(files);
    free(list);
    free(seen);
    uint32_t ui_frames = atomic_load_explicit(&g_prep_ui_frames, memory_order_relaxed);
    LOG("[shader-prep] prepared %d shipped + %d seen + %d compute (%zu unique cs indexed; %d found, %d missing, %d failed, %d bg compiling, ui=%d, ui_frames=%u); indexed %zu shaders in %d files (%d zst) in %.0f ms (index %.0f ms)\n",
        prepared, prepared_seen, prepared_cs, idx_cs_n, prepared + prepared_seen + prepared_cs, missing, failed,
        bg_pending, shown_ui ? 1 : 0, ui_frames,
        idx_n, idx_nfiles, idx_zst_files, ms_now() - t0, t_idx);
    return true;
}

void shader_prep_boot(const char *romfs) {
    const char *e = getenv("LARECOMP_SHADER_PREP");
    if (e && !atoi(e)) return;
    if (!romfs || !*romfs) return;
    g_prep_cancel = 0;
    shader_prep_run(romfs, NULL, &g_prep_cancel);
}
