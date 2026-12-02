// PEANUTS(plus): the texture serial -> registered IDs index (dm/gfx/vk_android/vka_tsidx.h; vka_tex.c treg / redirty_ids): against a plain id -> serial array, through
// random registrations, re-registrations under another serial and clears (serial 0), with serials that collide into one probe chain; the counts of live entries and
// tombstones, and the table staying small under a churn of short-lived serials
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../gfx/vk_android/vka_tsidx.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)
static uint64_t rng = 88172645463325252ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

enum { NID = 4096 };
static uint64_t ser[NID];   // the model: each ID's serial (0 = none)
static void reg(tsx *x, int id, uint64_t s) { if (ser[id] != s) { tsx_del(x, ser[id], id); tsx_add(x, s, id); } ser[id] = s; }   // as vka_tex.c treg
static void check(const tsx *x, uint64_t lo, uint64_t hi) {
    size_t l = 0, t = 0; for (size_t i = 0; i < x->cap; i++) { if (x->e[i].serial == TSX_TOMB) t++; else if (x->e[i].serial) l++; }
    CHECK(l == x->live && t == x->tomb, "counts live %zu/%zu tomb %zu/%zu", l, x->live, t, x->tomb);
    CHECK(!x->cap || x->live + x->tomb < x->cap, "no empty slot");
    for (uint64_t s = lo; s < hi; s++) {   // every serial's IDs are exactly the model's
        const tsx_ent *e = tsx_get(x, s); uint32_t want = 0;
        for (int id = 0; id < NID; id++) if (ser[id] == s) {
            want++; int seen = 0;
            for (uint32_t k = 0; e && k < e->n; k++) seen += e->ids[k] == id;
            CHECK(seen == 1, "serial %llu: ID %d seen %d times", (unsigned long long)s, id, seen);
        }
        CHECK((e ? e->n : 0) == want, "serial %llu: %u IDs, want %u", (unsigned long long)s, e ? e->n : 0, want);
        CHECK(!e || e->n, "serial %llu: an entry with no ID", (unsigned long long)s);
    }
}

int main(void) {
    tsx x = {0};
    // A few serials, many IDs each (an image registered under many IDs), moved around and cleared
    for (int r = 0; r < 20000; r++) { int id = (int)(rnd() % NID); uint64_t s = rnd() % 4 == 0 ? 0 : 1 + rnd() % 64; reg(&x, id, s); }
    check(&x, 1, 65);
    // Serials that land in one slot of a 1024-slot table (the hash's top bits), with tombstones among them
    uint64_t coll[32]; int nc = 0;
    for (uint64_t s = 1000; nc < 32; s++) if (tsx_slot(s, 1024) == tsx_slot(1000, 1024)) coll[nc++] = s;
    for (int id = 0; id < NID; id++) reg(&x, id, 0);
    CHECK(x.live == 0, "all cleared: %zu live", x.live);
    for (int i = 0; i < 32; i++) reg(&x, i, coll[i]);
    for (int i = 0; i < 32; i += 2) reg(&x, i, 0);   // tombstones in the chain
    for (int i = 0; i < 32; i += 2) reg(&x, 100 + i, coll[i + 1]);   // a live key behind tombstones: stored once
    check(&x, coll[0], coll[31] + 1);
    // Churn: each serial lives briefly (streaming textures): the table must not grow with the serials ever seen
    for (int id = 0; id < NID; id++) reg(&x, id, 0);
    uint64_t next = 1u << 20;
    for (int r = 0; r < 200000; r++) { int id = (int)(rnd() % 256); reg(&x, id, next++); }
    check(&x, next - 300, next);
    CHECK(x.cap <= 4096, "table grew to %zu slots for 256 live serials", x.cap);
    CHECK(!x.oom, "oom");
    for (size_t i = 0; i < x.cap; i++) if (x.e[i].serial && x.e[i].serial != TSX_TOMB) free(x.e[i].ids);
    free(x.e);
    printf(fails ? "t_android_tsidx: %d failures\n" : "t_android_tsidx: ok\n", fails);
    return fails != 0;
}
