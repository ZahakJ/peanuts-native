// PEANUTS: the time between the game's own presented frames (peanuts_frametime.h). Written on the present thread (pn_ft_note from peanuts_tick), read from
// the UI thread (Bridge.frameTimes over JNI, below). Each entry is one atomic word, stored relaxed; the write counter is stored with release after the entry and
// read with acquire, so a reader sees every entry the counter covers. An entry being overwritten while it is read can tear into an older or newer value: accepted.
#include "peanuts_frametime.h"
#include <stdatomic.h>
#include <time.h>

#define FT_MAX_DELTA_NS 1000000000ull   // a gap over 1 s is a pause, not a frame time

static _Atomic uint32_t g_ft[PN_FT_CAP];   // intervals in microseconds, entry i of the sequence at i % PN_FT_CAP
static _Atomic uint64_t g_w;               // how many intervals were ever stored
static uint64_t g_last_ns;                 // the previous presented frame (present thread only)
static int g_have_last;

void pn_ft_push(uint64_t now_ns) {
    if (!g_have_last) { g_last_ns = now_ns; g_have_last = 1; return; }
    uint64_t last = g_last_ns;
    g_last_ns = now_ns;
    if (now_ns < last || now_ns - last > FT_MAX_DELTA_NS) return;   // a clock that went back, or a pause
    uint64_t us = (now_ns - last + 500) / 1000;   // rounded to the microsecond
    if (us > UINT32_MAX) us = UINT32_MAX;
    uint64_t w = atomic_load_explicit(&g_w, memory_order_relaxed);
    atomic_store_explicit(&g_ft[w % PN_FT_CAP], (uint32_t)us, memory_order_relaxed);
    atomic_store_explicit(&g_w, w + 1, memory_order_release);
}

void pn_ft_note(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    pn_ft_push((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
}

int pn_ft_read(float *out_ms, int n) {
    if (!out_ms || n <= 0) return 0;
    uint64_t w = atomic_load_explicit(&g_w, memory_order_acquire);
    uint64_t stored = w < PN_FT_CAP ? w : PN_FT_CAP;
    uint64_t m = (uint64_t)n < stored ? (uint64_t)n : stored;
    for (uint64_t i = 0; i < m; i++) {
        uint32_t us = atomic_load_explicit(&g_ft[(w - m + i) % PN_FT_CAP], memory_order_relaxed);
        out_ms[i] = (float)us / 1000.0f;
    }
    return (int)m;
}

void pn_ft_reset(void) {
    atomic_store_explicit(&g_w, 0, memory_order_release);
    g_have_last = 0;
}

// ---- JNI: dev.peanuts.Bridge.frameTimes(float[] out) -> the number of values written (oldest first, milliseconds) ----
// Same guard as peanuts_services.c, whose JNI functions this library also holds.
#if defined(__ANDROID__)
#include <jni.h>
JNIEXPORT jint JNICALL Java_dev_peanuts_Bridge_frameTimes(JNIEnv *env, jclass cls, jfloatArray out) {
    (void)cls;
    if (!out) return 0;
    jsize n = (*env)->GetArrayLength(env, out);
    if (n > PN_FT_CAP) n = PN_FT_CAP;
    float buf[PN_FT_CAP];
    int m = pn_ft_read(buf, (int)n);
    if (m > 0) (*env)->SetFloatArrayRegion(env, out, 0, m, buf);
    return (jint)m;
}
#endif

// PEANUTS(plus): the on-screen intervals (the panel's actual present times, VK_GOOGLE_display_timing: how long each frame stayed on screen, generated frames
// included), a ring of their own beside the game's frame times, for the stats page's judder (Bridge.shownTimes); and the pace figures the replay already keeps
// (Bridge.paceStats). Both cost the present thread one store a present; nothing is computed unless the page asks
static _Atomic uint32_t g_st[PN_FT_CAP];
static _Atomic uint64_t g_sw;
void pn_st_push_ms(double ms) {
    if (!(ms > 0) || ms > 1000.0) return;
    uint64_t w = atomic_load_explicit(&g_sw, memory_order_relaxed);
    atomic_store_explicit(&g_st[w % PN_FT_CAP], (uint32_t)(ms * 1000.0 + 0.5), memory_order_relaxed);
    atomic_store_explicit(&g_sw, w + 1, memory_order_release);
}
int pn_st_read(float *out_ms, int n) {
    if (!out_ms || n <= 0) return 0;
    uint64_t w = atomic_load_explicit(&g_sw, memory_order_acquire), stored = w < PN_FT_CAP ? w : PN_FT_CAP, m = (uint64_t)n < stored ? (uint64_t)n : stored;
    for (uint64_t i = 0; i < m; i++) out_ms[i] = (float)atomic_load_explicit(&g_st[(w - m + i) % PN_FT_CAP], memory_order_relaxed) / 1000.0f;
    return (int)m;
}
#if defined(__ANDROID__)
JNIEXPORT jint JNICALL Java_dev_peanuts_Bridge_shownTimes(JNIEnv *env, jclass cls, jfloatArray out) {
    (void)cls;
    if (!out) return 0;
    jsize n = (*env)->GetArrayLength(env, out); if (n > PN_FT_CAP) n = PN_FT_CAP;
    float buf[PN_FT_CAP]; int m = pn_st_read(buf, (int)n);
    if (m > 0) (*env)->SetFloatArrayRegion(env, out, 0, m, buf);
    return (jint)m;
}
// out: [0] game frames a second, [1] frames shown a second (generated ones too), [2] GPU ms a frame (p50 over the last pace window), [3] the replay's CPU ms a frame,
// [4] the pager's level (0 idle, 1 gentle, 2 urgent), [5] pipeline compile ms a frame, [6] the panel's refresh in ms, [7] the frame step's hold in vsyncs (0 none),
// [8] the game's real target frame rate (nvn_game_fps_peek, -1 until the present thread has it: 60 at interval 1, 30 at interval 2 or a cap of 30, the cap otherwise). -1 for a figure not known. Returns 9 (fewer if out is shorter)
int nxhost_fps(float *out, int n) __attribute__((weak));
void vka_pace_pub(float *out, int n) __attribute__((weak));
uint64_t vka_panel_vsync(void) __attribute__((weak));
int nvn_fstep_hold(void) __attribute__((weak));
int nvn_game_fps_peek(void) __attribute__((weak));
int nxhost_fps_limit_get(void) __attribute__((weak));
JNIEXPORT jint JNICALL Java_dev_peanuts_Bridge_paceStats(JNIEnv *env, jclass cls, jfloatArray out) {
    (void)cls;
    if (!out) return 0;
    float v[9] = {-1, -1, -1, -1, -1, -1, -1, -1, -1}, f[6], p[4] = {-1, -1, -1, -1};
    if (nxhost_fps && nxhost_fps(f, 6)) { v[0] = f[0]; v[1] = f[1]; }
    if (vka_pace_pub) vka_pace_pub(p, 4);
    v[2] = p[0]; v[3] = p[1]; v[4] = p[2]; v[5] = p[3];
    if (vka_panel_vsync) { uint64_t r = vka_panel_vsync(); v[6] = r ? (float)(r / 1e6) : -1; }
    if (nvn_fstep_hold) v[7] = (float)nvn_fstep_hold();
    if (nvn_game_fps_peek) { int c = nvn_game_fps_peek(); v[8] = c > 0 ? (float)c : -1; }   // PEANUTS(plus): frames.json cap_fps (Tandem's Monitor); peek: never the first to ask (hle_nvn.c)
    // PEANUTS(plus): a frame limit under that rate is what the game aims at (a 40 cap, the steady frame rate's rung: hle_fpslock.c), not the 60 of presentation on the
    // host's own tick; asked only once the present thread has made its cap (c > 0), as above
    if (v[8] > 0 && nxhost_fps_limit_get) { int l = nxhost_fps_limit_get(); if (l > 0 && l < v[8]) v[8] = (float)l; }
    jsize n = (*env)->GetArrayLength(env, out); if (n > 9) n = 9;
    (*env)->SetFloatArrayRegion(env, out, 0, n, v);
    return (jint)n;
}
#endif
#if defined(__ANDROID__)
#include <stdio.h>
// PEANUTS(plus): overlay/FramesFile's frames.json into the game's log every 30 s ("[frames] {...}"), to check it against the pace lines
JNIEXPORT void JNICALL Java_dev_peanuts_Bridge_frameLog(JNIEnv *env, jclass cls, jstring s) {
    (void)cls;
    if (!s) return;
    const char *c = (*env)->GetStringUTFChars(env, s, NULL); if (!c) return;
    flockfile(stderr); fprintf(stderr, "[dm] [frames] %s\n", c); funlockfile(stderr);
    (*env)->ReleaseStringUTFChars(env, s, c);
}
#endif
