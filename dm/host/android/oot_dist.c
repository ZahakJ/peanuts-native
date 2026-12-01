// SPDX-License-Identifier: MIT
// PEANUTS(plus): The Legend of Zelda: Ocarina of Time (Switch 2), main v131072 (build ID e0f3ccfaf50065ae4ea01eb5aeb13b1a): how far the game draws.
//
// Adapted from hidayat077/Polar (MIT; dm/host/android/oot_shadow.c, oot_fog.c and oot_wide.c far_fix, after Banana Native's study of the same build), android/NOTICE.md.
// Polar puts its two new sites on rewriter gates (patches.py OBS rows), which changes the rewritten main and so needs Prepare again. Here they are runtime probes instead
// (probe.c probe_main_at: a brk at the instruction, checked against the build's own word, x16 dead at each site), so a pack prepared before works as it is. The draw
// distance rides the camera gates the aspect fix already has (oot_wide.c calls oot_far_fix).
//
// Shadow range (DM_OOT_SHADOW_RANGE=<10..20000>, game units, about metres). The scene's cascaded depth shadow (agl DepthShadow) keeps its cascade count at +0x250 and a pointer
// to n + 1 split distances at +0x330. Every frame its view update copies them from the scene config (Main.gsys__ModelSceneConfigParam: 3 cascades, splits 2, 32, 64, far 3000)
// and calls the cascade fit (main+0x712f40). So the last of the three 1000x1000 maps covers 64..3000 m, while the gameplay scenes fade the dynamic shadow out from 80 to 200 m
// (agl ShadowPrePassParam DynamicShadowFarFadeStart / End; the far static shadow map takes over): most of what that cascade draws is never seen. The probe on the fit's first
// load (main+0x712f60, ldr w8,[x0,#0x250]; x0 the depth shadow) caps the last split at the range; an inner split that would no longer fit is pulled down to its share
// (split[0] + (range - split[0]) * i / n). The game's own values are remembered, so a new range or none gives them back and nothing accumulates.
//
// Draw distance (DM_OOT_DRAW_DISTANCE=<10..20000>). The main camera's sead::PerspectiveProjection keeps its near plane at +0x98 and far plane at +0x9c (25000 in play); the
// matrix update and the game's frustum culling read them. oot_far_fix caps the far plane at near + d on the same five camera gates and the same "16:9 camera" test as the
// aspect fix: what lies beyond is clipped and the game's own culling drops it. A fidelity trade: far scenery is cut off.
//
// Fog at the cut (DM_OOT_FOG_AT_CUT=<1..3>, only with a draw distance). agl's sky (the scene manager's main sky at [manager+0xc98]) holds two linear distance fogs as
// agl::utl::Parameter<float> values (value at parameter + 0x18): scatter near +0x880 / far +0x8a0 / density +0x8c0 / atten +0x8e0, adhoc near +0x920 / far +0x940. The manager
// writes their terms into constant buffers every frame. Probes where it loads the sky before both consumers, the view update (main+0x4747dc, ldr x8,[x19,#0xc98]) and the
// scene draw (main+0x6428a4, ldr x0,[x21,#0xc98]), move a fog that ends beyond 0.95 d to fade in from the level's start and be full at 0.95 d, so the cut ends in the game's
// own haze. Levels (Polar's phone sweep): 1 start 0.50 d; 2 start 0.35 d, scatter density x3; 3 start 0.20 d, density and atten x3.
//
// All three are read through the replay's switch table (vka_env_str: env.txt, the profile's vk_tune, live control, DM_VK_AB phases) at each hit, cached per change generation.
// The probes are placed only when a switch (or a DM_VK_AB variant) names them, so a game that uses none of this runs without them.
#include "hle.h"
#include "dm.h"
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OOT_MAIN_BUILD "e0f3ccfaf50065ae4ea01eb5aeb13b1a"
int probe_main_at(uint64_t off, uint32_t want, void (*fn)(ucontext_t *uc));
extern int vka_env_str(const char *key, char *out, size_t n) __attribute__((weak));
extern _Atomic uint32_t vka_env_gen __attribute__((weak));

static float rdf(uint64_t a) { float f; memcpy(&f, (void *)(uintptr_t)a, 4); return f; }
static void wrf(uint64_t a, float f) { memcpy((void *)(uintptr_t)a, &f, 4); }
static uint32_t bits(float v) { uint32_t u; memcpy(&u, &v, 4); return u; }

static int env_raw(const char *key, char *out, size_t n) {
    if (&vka_env_str) return vka_env_str(key, out, n);
    const char *e = getenv(key); if (!e || !*e) return 0;
    snprintf(out, n, "%s", e); return 1;
}
// A number switch, read again after each change of the switch table: 0 when unset or outside lo..hi
typedef struct { _Atomic uint32_t gen; _Atomic uint32_t v; } envc_t;   // v: the float's bits
static float env_num(envc_t *c, const char *key, double lo, double hi) {
    uint32_t g = &vka_env_gen ? atomic_load_explicit(&vka_env_gen, memory_order_relaxed) : 1;
    if (g && atomic_load_explicit(&c->gen, memory_order_acquire) == g) { uint32_t u = atomic_load_explicit(&c->v, memory_order_relaxed); float f; memcpy(&f, &u, 4); return f; }
    char b[64]; float v = 0;
    if (env_raw(key, b, sizeof b)) { char *end; double d = strtod(b, &end); if (!*end && d >= lo && d <= hi) v = (float)d; }
    atomic_store_explicit(&c->v, bits(v), memory_order_relaxed); atomic_store_explicit(&c->gen, g, memory_order_release);
    return v;
}
static envc_t g_c_range, g_c_dist, g_c_fog;
static float shadow_range(void) { return env_num(&g_c_range, "DM_OOT_SHADOW_RANGE", 10, 20000); }
static float draw_distance(void) { return env_num(&g_c_dist, "DM_OOT_DRAW_DISTANCE", 10, 20000); }
static int fog_level(void) { return (int)env_num(&g_c_fog, "DM_OOT_FOG_AT_CUT", 1, 3); }

// A float field the host may write: the game's value is what is there unless it is the value written here (then the one it replaced)
typedef struct { uint64_t at; float orig, wrote; } kept_t;
static kept_t *kept_of(kept_t *t, unsigned n, uint64_t at) { for (unsigned i = 0; i < n; i++) if (t[i].at == at) return &t[i]; return NULL; }
static float game_value(kept_t *t, unsigned n, uint64_t at) {
    float cur = rdf(at); kept_t *e = kept_of(t, n, at);
    if (!e) return cur;
    if (bits(cur) != bits(e->wrote)) e->orig = cur;   // the game wrote a fresh value
    return e->orig;
}
static void put(kept_t *t, unsigned n, unsigned *next, uint64_t at, float v, float game) {
    kept_t *e = kept_of(t, n, at);
    if (!e) {
        if (bits(v) == bits(game)) return;   // never written and nothing to write
        e = &t[(*next)++ % n]; e->at = at; e->orig = game;
    }
    if (bits(rdf(at)) != bits(v)) wrf(at, v);
    e->wrote = v;
}

// ---- shadow range ----
enum { DS_NUM = 0x250, DS_SPLITS = 0x330, DS_MAXNUM = 0x388, SH_MAX = 4 };
static kept_t g_sh[16]; static unsigned g_sh_next;
static pthread_mutex_t g_sh_lock = PTHREAD_MUTEX_INITIALIZER;
static float g_sh_logged_range = -1, g_sh_logged_last = -1; static unsigned g_sh_nlogged;

static void shadow_fit(uint64_t ds) {
    if (!ds || (ds & 7)) return;
    int n = 0, max = 0; uint64_t sp = 0;
    memcpy(&n, (void *)(uintptr_t)(ds + DS_NUM), 4); memcpy(&max, (void *)(uintptr_t)(ds + DS_MAXNUM), 4); memcpy(&sp, (void *)(uintptr_t)(ds + DS_SPLITS), 8);
    if (n < 1) n = 1;   // as the fit clamps it: at least one cascade, at most the cascades made
    if (max < n) n = max;
    if (n < 1 || n > SH_MAX || !sp || (sp & 3)) return;
    float range = shadow_range();
    pthread_mutex_lock(&g_sh_lock);
    float src[SH_MAX + 1], out[SH_MAX + 1];
    int ok = 1;
    for (int i = 0; i <= n; i++) {
        src[i] = game_value(g_sh, 16, sp + 4 * (uint64_t)i);
        if (!isfinite(src[i]) || src[i] < 0 || src[i] > 1e6f || (i && !(src[i] > src[i - 1]))) ok = 0;   // no splits the game made
    }
    if (ok) {
        memcpy(out, src, sizeof out);
        if (range > 0 && src[n] > range && range > src[0]) {
            out[n] = range;
            for (int i = 1; i < n; i++) { float share = src[0] + (range - src[0]) * (float)i / (float)n; if (out[i] > share) out[i] = share; }
        }
        for (int i = 0; i <= n; i++) put(g_sh, 16, &g_sh_next, sp + 4 * (uint64_t)i, out[i], src[i]);
        if (g_sh_nlogged < 32 && (range != g_sh_logged_range || src[n] != g_sh_logged_last)) {
            g_sh_nlogged++; g_sh_logged_range = range; g_sh_logged_last = src[n];
            char a[96] = "", b[96] = "";
            for (int i = 0, la = 0, lb = 0; i <= n; i++) { la += snprintf(a + la, sizeof a - la, " %.1f", src[i]); lb += snprintf(b + lb, sizeof b - lb, " %.1f", out[i]); }
            LOG("oot shadow: %d cascades, the game's splits%s -> %s (DM_OOT_SHADOW_RANGE %.0f)", n, a, memcmp(out, src, sizeof(float) * (size_t)(n + 1)) ? b + 1 : "kept", range);
        }
    }
    pthread_mutex_unlock(&g_sh_lock);
}
static void shadow_cb(ucontext_t *uc) { shadow_fit(PLAT_UC_X(uc, 0)); }

// ---- draw distance (oot_wide.c's camera gates call this for each 16:9 perspective projection) ----
enum { P_NEAR = 0x98, P_FAR = 0x9c };
static kept_t g_far[16]; static unsigned g_far_next;
static pthread_mutex_t g_far_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned g_far_logged;
static _Atomic int g_far_used;   // a distance was ever set: before that the camera is never touched
void oot_far_fix(uint64_t proj) {
    float d = draw_distance();
    if (!d && !atomic_load_explicit(&g_far_used, memory_order_relaxed)) return;
    if (strcmp(dm_main_build(), OOT_MAIN_BUILD)) return;
    if (d) atomic_store_explicit(&g_far_used, 1, memory_order_relaxed);
    pthread_mutex_lock(&g_far_lock);
    float nr = rdf(proj + P_NEAR), fr = game_value(g_far, 16, proj + P_FAR);
    if (nr >= 0.0f && nr < fr && fr < 1e8f) {   // planes the game made
        float nf = d && fr > nr + d ? nr + d : fr;
        unsigned k = atomic_load_explicit(&g_far_logged, memory_order_relaxed);
        if (k < 8 && bits(nf) != bits(rdf(proj + P_FAR))) { atomic_store_explicit(&g_far_logged, k + 1, memory_order_relaxed);
            LOG("oot far: projection %#llx near %.3f far %.1f -> %.1f (DM_OOT_DRAW_DISTANCE %.0f)", (unsigned long long)proj, nr, fr, nf, d); }
        put(g_far, 16, &g_far_next, proj + P_FAR, nf, fr);
    }
    pthread_mutex_unlock(&g_far_lock);
}

// ---- fog at the cut ----
enum { M_SKY = 0xc98, S_SC_NEAR = 0x880, S_SC_FAR = 0x8a0, S_SC_DENSITY = 0x8c0, S_SC_ATTEN = 0x8e0, S_AD_NEAR = 0x920, S_AD_FAR = 0x940 };
#define FOG_FULL 0.95f
static const struct { int start, density, atten; } k_levels[4] = {{0, 100, 100}, {50, 100, 100}, {35, 300, 100}, {20, 300, 300}};
static kept_t g_fog[16]; static unsigned g_fog_next;
static pthread_mutex_t g_fog_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_fog_nlogged; static uint64_t g_fog_logged_key = UINT64_MAX;

static int fog_pair(uint64_t sky, int near_off, int far_off, float d, int from, float *gn, float *gf) {
    float n = game_value(g_fog, 16, sky + near_off), f = game_value(g_fog, 16, sky + far_off), nn = n, nf = f;
    *gn = n; *gf = f;
    int ok = n >= -5000.0f && n < f && f < 1e7f;   // the parameter's own range (Min -5000), and a fog the game made
    if (ok && d > 0 && f > d * FOG_FULL) { nf = d * FOG_FULL; nn = d * (float)from / 100.0f; }
    put(g_fog, 16, &g_fog_next, sky + near_off, nn, n);
    put(g_fog, 16, &g_fog_next, sky + far_off, nf, f);
    return bits(nf) != bits(f);
}
static float fog_scale(uint64_t at, int pct) {
    float g = game_value(g_fog, 16, at), v = g;
    if (pct != 100 && g >= 0.0f && g < 1e6f) v = g * (float)pct / 100.0f;
    put(g_fog, 16, &g_fog_next, at, v, g);
    return g;
}
static void fog_at(uint64_t mgr) {
    uint64_t sky = 0;
    if (!mgr || (mgr & 7)) return;
    memcpy(&sky, (void *)(uintptr_t)(mgr + M_SKY), 8);
    if (!sky || (sky & 7)) return;
    int lv = fog_level();
    float d = lv ? draw_distance() : 0;
    pthread_mutex_lock(&g_fog_lock);
    if (d || g_fog_next) {   // nothing to do until first used; after that the game's values go back when it is off
        int from = d ? k_levels[lv].start : 0, dens = d ? k_levels[lv].density : 100, att = d ? k_levels[lv].atten : 100;
        float sn, sf, an, af;
        int ms = fog_pair(sky, S_SC_NEAR, S_SC_FAR, d, from, &sn, &sf), ma = fog_pair(sky, S_AD_NEAR, S_AD_FAR, d, from, &an, &af);
        float gd = fog_scale(sky + S_SC_DENSITY, dens), ga = fog_scale(sky + S_SC_ATTEN, att);
        uint64_t key = (uint64_t)d << 8 | (uint64_t)lv;
        if (g_fog_nlogged < 32 && key != g_fog_logged_key) {
            g_fog_nlogged++; g_fog_logged_key = key;
            LOG("oot fog: draw distance %.0f, level %d%s: scatter fog %.1f..%.1f%s, adhoc fog %.1f..%.1f%s; scatter density %.3f -> %.3f, atten %.3f -> %.3f", d, lv,
                d ? "" : " (off: the game's own)", sn, sf, ms ? " -> pulled to the cut" : "", an, af, ma ? " -> pulled to the cut" : "", gd, rdf(sky + S_SC_DENSITY), ga, rdf(sky + S_SC_ATTEN));
        }
    }
    pthread_mutex_unlock(&g_fog_lock);
}
static void fog_view_cb(ucontext_t *uc) { fog_at(PLAT_UC_X(uc, 19)); }
static void fog_draw_cb(ucontext_t *uc) { fog_at(PLAT_UC_X(uc, 21)); }

// ---- placing the probes ----
static int named(const char *key) {   // the switch is set, or a DM_VK_AB variant sets it
    char b[1024];
    if (env_raw(key, b, sizeof b)) return 1;
    return env_raw("DM_VK_AB", b, sizeof b) && strstr(b, key);
}
void oot_dist_install(void) {
    if (strcmp(dm_main_build(), OOT_MAIN_BUILD)) return;
    if (named("DM_OOT_SHADOW_RANGE")) {
        if (probe_main_at(0x712f60, 0xb9425008u, shadow_cb)) LOG("oot shadow: the cascade fit at main+0x712f60 probed (DM_OOT_SHADOW_RANGE)");
        else LOG("[RED] oot shadow: main+0x712f60 is not ldr w8,[x0,#0x250]: the game's own shadow range");
    }
    if (named("DM_OOT_FOG_AT_CUT")) {
        int a = probe_main_at(0x4747dc, 0xf9464e68u, fog_view_cb), b = probe_main_at(0x6428a4, 0xf9464ea0u, fog_draw_cb);
        if (a && b) LOG("oot fog: the sky loads at main+0x4747dc and main+0x6428a4 probed (DM_OOT_FOG_AT_CUT)");
        else LOG("[RED] oot fog: main+0x4747dc %s, main+0x6428a4 %s: fog at the cut partly or not placed", a ? "probed" : "not the sky load", b ? "probed" : "not the sky load");
    }
}
