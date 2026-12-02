// PEANUTS(plus): texture serial -> the texture IDs registered with it (vka_tex.c treg keeps it; redirty_ids reads it). The includer holds g_tmu.
// redirty_ids found the IDs naming an image by walking every registered ID and looking each one's serial up in the serial map: Mario Kart World keeps ~1,800 MiB of
// images against a 1,024 MiB cache limit while racing, so the cache evicts about one image every frame, and that walk was 31 % of the replay thread's CPU (AYN Thor,
// plus120, simpleperf over 20 s of a Grand Prix race). With this index an image's IDs are those of its serials, found directly.
// Open addressing with tombstones (as vka_smap.h); a serial with no ID left is a tombstone; the table is made again when tombstones fill it. Tested by dm/host/tests/t_android_tsidx.c
#ifndef VKA_TSIDX_H
#define VKA_TSIDX_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define TSX_TOMB (~0ull)
typedef struct { uint64_t serial; int *ids; uint32_t n, cap; } tsx_ent;   // serial 0 = empty
typedef struct { tsx_ent *e; size_t cap, live, tomb; int oom; } tsx;     // oom: an allocation failed once; the index is incomplete from then on (callers fall back to the walk)

static size_t tsx_slot(uint64_t s, size_t cap) { return (size_t)((s * 0x9E3779B97F4A7C15ull) >> 20) & (cap - 1); }
static tsx_ent *tsx_get(const tsx *x, uint64_t s) {
    if (!x->cap || !s || s == TSX_TOMB) return NULL;
    for (size_t i = tsx_slot(s, x->cap);; i = (i + 1) & (x->cap - 1)) { if (x->e[i].serial == s) return &x->e[i]; if (!x->e[i].serial) return NULL; }
}
static int tsx_rebuild(tsx *x, size_t cap) {
    tsx_ent *n = calloc(cap, sizeof *n);
    if (!n) return 0;
    for (size_t i = 0; i < x->cap; i++) if (x->e[i].serial && x->e[i].serial != TSX_TOMB) {
        size_t j = tsx_slot(x->e[i].serial, cap); while (n[j].serial) j = (j + 1) & (cap - 1);
        n[j] = x->e[i];
    }
    free(x->e); x->e = n; x->cap = cap; x->tomb = 0; return 1;
}
static void tsx_add(tsx *x, uint64_t s, int id) {
    if (!s || s == TSX_TOMB || x->oom) return;
    tsx_ent *e = tsx_get(x, s);
    if (!e) {
        if ((x->live + x->tomb + 1) * 2 > x->cap) {
            size_t c = x->cap ? x->cap : 1024; while ((x->live + 1) * 4 > c) c *= 2;
            if (!tsx_rebuild(x, c) && x->live + x->tomb + 1 >= x->cap) { x->oom = 1; return; }
        }
        size_t i = tsx_slot(s, x->cap);
        while (x->e[i].serial && x->e[i].serial != TSX_TOMB) i = (i + 1) & (x->cap - 1);
        if (x->e[i].serial == TSX_TOMB) x->tomb--;
        x->e[i] = (tsx_ent){s, NULL, 0, 0}; x->live++; e = &x->e[i];
    }
    for (uint32_t k = 0; k < e->n; k++) if (e->ids[k] == id) return;
    if (e->n == e->cap) { uint32_t c = e->cap ? e->cap * 2 : 2; int *p = realloc(e->ids, c * sizeof *p); if (!p) { x->oom = 1; return; } e->ids = p; e->cap = c; }
    e->ids[e->n++] = id;
}
static void tsx_del(tsx *x, uint64_t s, int id) {
    tsx_ent *e = tsx_get(x, s);
    if (!e) return;
    for (uint32_t k = 0; k < e->n; k++) if (e->ids[k] == id) { e->ids[k] = e->ids[--e->n]; break; }
    if (!e->n) { free(e->ids); e->ids = NULL; e->cap = 0; e->serial = TSX_TOMB; x->live--; x->tomb++; }
}
#endif
