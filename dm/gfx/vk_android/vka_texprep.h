// PEANUTS(plus): the texture-preparation thread's bookkeeping (vka_texprep.inc in vka_tex.c): the requests the game's registrations feed it, the textures it has in hand
// and whether one it made may be published. Pure (no Vulkan, no locks): the includer holds the texture table's lock around every call. Tested by dm/host/tests/t_android_texprep.c
//   - A request is (texture ID, serial), pushed when the game registers a texture that has no image yet (treg). The ring keeps the newest PRQ_N; an older one pushed out is
//     dropped (the replay makes that texture as before).
//   - A texture in hand ("in flight") is claimed by serial with its storage range and the GPU-write sequence its content snapshot included. Two events spoil it while the
//     thread works without the lock: the replay needs the serial first and makes the image itself (prq_cancel), and a GPU write into the range that the snapshot did not
//     include is dropped from the write list as done (prq_gw_done: the replay's re-upload of images over the range cannot see an image that is not live yet).
//   - prq_verdict decides at publish: only an untouched claim whose serial has no image, whose storage no live image covers, whose pool is the same, which the CPU did not
//     write since the dirty stamp and over which no GPU write is pending past its snapshot is published; anything else is discarded and the replay makes it as before.
#ifndef VKA_TEXPREP_H
#define VKA_TEXPREP_H
#include <stdint.h>
#include <string.h>

enum { PRQ_N = 1024, PRQ_FLY = 32 };
typedef struct { int id; uint64_t serial; } prq_req;
typedef struct { prq_req r[PRQ_N]; uint32_t head, tail; uint64_t pushed, dropped; } prq_ring;   // head: next to pop, tail: next to fill (both count up)

static int prq_push(prq_ring *q, int id, uint64_t serial) {   // 1 = queued; 0 = the oldest was pushed out to make room
    int full = q->tail - q->head >= PRQ_N;
    if (full) { q->head++; q->dropped++; }
    q->r[q->tail % PRQ_N] = (prq_req){id, serial}; q->tail++; q->pushed++;
    return !full;
}
static int prq_pop(prq_ring *q, prq_req *out) { if (q->head == q->tail) return 0; *out = q->r[q->head % PRQ_N]; q->head++; return 1; }
static uint32_t prq_len(const prq_ring *q) { return q->tail - q->head; }

enum { PF_USED = 1, PF_CANCEL = 2, PF_STALE = 4 };
typedef struct { uint64_t serial, lo, hi, gw_seen; uint8_t fl; } prq_fly;
typedef struct { prq_fly f[PRQ_FLY]; int n; } prq_set;   // n: claims held

static prq_fly *prq_find(prq_set *s, uint64_t serial) {
    for (int i = 0; i < PRQ_FLY && s->n; i++) if ((s->f[i].fl & PF_USED) && s->f[i].serial == serial) return &s->f[i];
    return NULL;
}
// NULL: no room, or the serial is in hand already
static prq_fly *prq_claim(prq_set *s, uint64_t serial, uint64_t lo, uint64_t hi, uint64_t gw_seen) {
    if (!serial || prq_find(s, serial)) return NULL;
    for (int i = 0; i < PRQ_FLY; i++) if (!(s->f[i].fl & PF_USED)) { s->f[i] = (prq_fly){serial, lo, hi, gw_seen, PF_USED}; s->n++; return &s->f[i]; }
    return NULL;
}
static void prq_release(prq_set *s, prq_fly *f) { if (f && (f->fl & PF_USED)) { memset(f, 0, sizeof *f); s->n--; } }
// A claim over the same storage (another texture object of it): the replay would share one image between them
static int prq_has_lo(const prq_set *s, uint64_t lo) { for (int i = 0; i < PRQ_FLY && s->n; i++) if ((s->f[i].fl & PF_USED) && s->f[i].lo == lo) return 1; return 0; }
// The replay is making serial's image itself: 1 when it was in hand (the thread's image will be discarded)
static int prq_cancel(prq_set *s, uint64_t serial) { prq_fly *f = s->n ? prq_find(s, serial) : NULL; if (f) f->fl |= PF_CANCEL; return f != NULL; }
// A done GPU write [lo, hi) with sequence seq leaves the write list: claims over it whose snapshot did not include it are stale. Returns how many it spoiled
static int prq_gw_done(prq_set *s, uint64_t lo, uint64_t hi, uint64_t seq) {
    int n = 0;
    for (int i = 0; i < PRQ_FLY && s->n; i++) { prq_fly *f = &s->f[i];
        if ((f->fl & PF_USED) && lo < f->hi && f->lo < hi && f->gw_seen < seq && !(f->fl & PF_STALE)) { f->fl |= PF_STALE; n++; } }
    return n;
}
// Why a made image is not published (PV_OK: it is)
enum { PV_OK, PV_CANCEL, PV_STALE, PV_MADE, PV_SHARED, PV_POOL, PV_CPU, PV_GPU, PV_SUBMIT, PV_N };
static const char *const prq_why[PV_N] = {"published", "the replay made it first", "a GPU write it missed", "an image of its serial exists", "a live image over its storage",
                                          "its pool was finalized", "the CPU wrote it since", "a pending GPU write over it", "not submitted"};
// in_map: the serial has an image; live_over: a live image starts at its storage or at a parent's; pool_ok: its pool is the one registered; cpu_dirty: written since the
// stamp; gw_pending: a GPU write past its snapshot is still in the list over its range; submitted: its copy went to the queue
static int prq_verdict(const prq_fly *f, int submitted, int in_map, int live_over, int pool_ok, int cpu_dirty, int gw_pending) {
    if (!submitted) return PV_SUBMIT;
    if (f->fl & PF_CANCEL) return PV_CANCEL;
    if (f->fl & PF_STALE) return PV_STALE;
    if (in_map) return PV_MADE;
    if (live_over) return PV_SHARED;
    if (!pool_ok) return PV_POOL;
    if (cpu_dirty) return PV_CPU;
    if (gw_pending) return PV_GPU;
    return PV_OK;
}
#endif
