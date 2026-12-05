// PEANUTS(plus): the texture-preparation thread's bookkeeping (dm/gfx/vk_android/vka_texprep.h; vka_texprep.inc): the request ring (order, the oldest pushed out when
// full), claims (one per serial, room for PRQ_FLY), the two events that spoil a claim while the thread works unlocked (the replay making the serial, a GPU write the
// claim's snapshot lacks leaving the write list), and the publish verdict over every combination of its inputs. Then a model run: a random interleaving of a
// worker and a replay over a few serials, checked against the rule that an image is published only when no spoiling event touched its claim
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../gfx/vk_android/vka_texprep.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)
static uint64_t rng = 88172645463325252ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static prq_ring Q; static prq_set S;

static void ring(void) {
    memset(&Q, 0, sizeof Q); prq_req r;
    CHECK(!prq_pop(&Q, &r), "empty ring pops");
    for (int i = 1; i <= 10; i++) CHECK(prq_push(&Q, i, 100 + i), "push %d", i);
    for (int i = 1; i <= 10; i++) CHECK(prq_pop(&Q, &r) && r.id == i && r.serial == 100u + i, "order %d", i);
    CHECK(!prq_len(&Q), "drained");
    for (int i = 0; i < PRQ_N + 5; i++) prq_push(&Q, i, (uint64_t)i + 1);   // five pushed out
    CHECK(prq_len(&Q) == PRQ_N && Q.dropped == 5, "full ring: len %u dropped %llu", prq_len(&Q), (unsigned long long)Q.dropped);
    CHECK(prq_pop(&Q, &r) && r.id == 5, "the oldest left is the sixth (%d)", r.id);
}
static void claims(void) {
    memset(&S, 0, sizeof S);
    prq_fly *a = prq_claim(&S, 7, 0x1000, 0x2000, 3);
    CHECK(a && S.n == 1, "claim");
    CHECK(!prq_claim(&S, 7, 0x1000, 0x2000, 3), "one claim per serial");
    CHECK(!prq_claim(&S, 0, 0x1000, 0x2000, 3), "serial 0 is no texture");
    CHECK(!prq_cancel(&S, 8) && prq_cancel(&S, 7) && (a->fl & PF_CANCEL), "cancel by serial");
    prq_release(&S, a); CHECK(S.n == 0 && !prq_find(&S, 7), "released");
    prq_release(&S, a); CHECK(S.n == 0, "a second release changes nothing");
    prq_fly *f[PRQ_FLY];
    for (int i = 0; i < PRQ_FLY; i++) CHECK((f[i] = prq_claim(&S, 1000 + i, 0, 1, 0)) != NULL, "claim %d", i);
    CHECK(!prq_claim(&S, 5000, 0, 1, 0), "no room past PRQ_FLY");
    prq_release(&S, f[3]); CHECK(prq_claim(&S, 5000, 0, 1, 0) != NULL, "room again after a release");
    // GPU writes: only claims over the range whose snapshot predates the write
    memset(&S, 0, sizeof S);
    prq_fly *b = prq_claim(&S, 1, 0x1000, 0x2000, 10), *c = prq_claim(&S, 2, 0x3000, 0x4000, 10), *d = prq_claim(&S, 3, 0x1800, 0x1900, 20);
    CHECK(prq_gw_done(&S, 0x1fff, 0x3001, 15) == 2 && (b->fl & PF_STALE) && (c->fl & PF_STALE) && !(d->fl & PF_STALE), "a write over b and c (seq 15), d saw it");
    CHECK(prq_gw_done(&S, 0x2000, 0x3000, 99) == 0, "a write between the ranges (end exclusive) spoils none");
    CHECK(prq_gw_done(&S, 0x1850, 0x1860, 20) == 0 && !(d->fl & PF_STALE), "seq equal to the snapshot's: included");
    CHECK(prq_gw_done(&S, 0x1850, 0x1860, 21) == 1 && (d->fl & PF_STALE), "a later one spoils d");
}
static void verdicts(void) {
    for (int m = 0; m < 1 << 9; m++) {
        prq_fly f = {9, 0, 1, 0, (uint8_t)(PF_USED | (m & 1 ? PF_CANCEL : 0) | (m & 2 ? PF_STALE : 0))};
        int sub = !(m & 4), map = (m >> 3) & 1, live = (m >> 4) & 1, pool = !((m >> 5) & 1), cpu = (m >> 6) & 1, gw = (m >> 7) & 1;
        int v = prq_verdict(&f, sub, map, live, pool, cpu, gw);
        int clean = !(m & 0xff);
        CHECK((v == PV_OK) == clean, "mask %#x: verdict %d (%s)", m, v, prq_why[v]);
        if (!clean) CHECK(v > PV_OK && v < PV_N, "mask %#x: a reason", m);
    }
}
// Model: serials 1..NS over disjoint ranges. The worker claims, works (events may come meanwhile), then decides; the replay may make any serial at any time (its
// image then exists: map). An image may be published only if neither the replay nor a missed write touched it during its claim, and never twice for one serial
enum { NS = 6 };
static void model(void) {
    for (int round = 0; round < 2000; round++) {
        memset(&S, 0, sizeof S);
        int in_map[NS + 1] = {0}, published[NS + 1] = {0}; uint64_t gwseq = 1;
        prq_fly *fl[NS + 1] = {0}; int touched[NS + 1] = {0}; uint64_t seen[NS + 1] = {0};
        for (int step = 0; step < 60; step++) {
            int s = 1 + (int)(rnd() % NS); uint64_t lo = (uint64_t)s * 0x10000, hi = lo + 0x8000;
            switch (rnd() % 5) {
            case 0:   // the worker claims s (unless it has an image, or a claim)
                if (!in_map[s] && !fl[s]) { seen[s] = gwseq - 1; fl[s] = prq_claim(&S, (uint64_t)s, lo, hi, seen[s]); touched[s] = 0; CHECK(fl[s] != NULL, "claim %d", s); }
                break;
            case 1:   // the replay needs s and makes it
                if (!in_map[s]) { if (prq_cancel(&S, (uint64_t)s)) touched[s] = 1; in_map[s] = 1; }
                break;
            case 2: { // a GPU write over s (recorded now: newer than any snapshot taken before), done and dropped from the list at once
                uint64_t q = gwseq++; int n = prq_gw_done(&S, lo + 0x100, lo + 0x200, q);
                CHECK(n == (fl[s] && !(fl[s]->fl & PF_STALE) ? 0 : n) || n == 1, "write count %d", n);
                if (fl[s] && seen[s] < q) touched[s] = 1;
                break; }
            case 3:   // the replay's image of s is evicted
                in_map[s] = 0; break;
            default:   // the worker decides s
                if (fl[s]) {
                    int v = prq_verdict(fl[s], 1, in_map[s], 0, 1, 0, 0);
                    CHECK((v == PV_OK) == (!touched[s] && !in_map[s]), "serial %d: verdict %s, touched %d, in map %d", s, prq_why[v], touched[s], in_map[s]);
                    if (v == PV_OK) { CHECK(!in_map[s], "published over an image"); in_map[s] = 1; published[s]++; }
                    prq_release(&S, fl[s]); fl[s] = NULL;
                }
            }
        }
        int n = 0; for (int i = 0; i < PRQ_FLY; i++) n += (S.f[i].fl & PF_USED) != 0;
        CHECK(n == S.n, "claims counted %d, held %d", S.n, n);
    }
}
int main(void) {
    ring(); claims(); verdicts(); model();
    if (fails) { printf("t_android_texprep: %d failures\n", fails); return 1; }
    printf("t_android_texprep: ok\n");
    return 0;
}
