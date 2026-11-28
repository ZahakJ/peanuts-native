// GPU time by step (DM_VK_GPUPROF=n, live): one frame in every n (n >= 1) gets a GPU timestamp after each full barrier the replay records (vka_barrier) and at the start of
// each submission and of each part of one (vka_exec.c chunk). Every full barrier waits for all earlier work, so the time between two timestamps is the GPU time of what was
// recorded between them: one render pass, or the clears / copies / uploads of one op. Once the frame's last submission is done the log gets one "gpu prof" block:
// the frame's GPU time by kind (passes, dispatches, transfers, barriers with nothing between them) and the steps that cost most, each with the recording site of the barrier that
// ended it (file:line), the draws in it and the pass's attachments. Gaps between submissions and parts (the GPU waiting for recording) are left out.
// Each step also names what ran in it (vka_gp_note from vka_draw / vka_dispatch): vertex, mesh and compute counts and the most used shaders (geometry key / pixel key,
// with their draws or workgroups); a "by compute shader" line sums the dispatch steps' time by compute shader key (every dispatch ends in a full barrier: its own step).
// It costs a stall per profiled frame (timestamps), nothing when off (one cached switch read per submission).
// DM_VK_GPUPROF_SPLIT=n (live, 0 = off): in the profiled frame only, a render pass is ended after every n draws (vka_exec.c chunk_check) and the next draw opens it again over
// the same targets (loadOp LOAD, as DM_VK_CHUNK_PASS does), so each step holds n draws (one with n = 1) and the frame's draws get a GPU time each. A pass cannot be timed
// inside on a tiler (its draws run bin by bin), so this is the per-draw split. Each split adds the pass's load and store (and on a tiler a binning pass) to its step: the
// report takes the cheapest step of each pass shape as that overhead (the floor) and gives each draw key its time above it ("gpu prof split:" lines, by vertex / pixel
// key pair and by pixel key). The profiled frame then costs far more than the others (thousands of passes); its relative split is what counts
// PEANUTS: every profiled frame also feeds a summary over a window ("Summary" below: a "gpu sum" block every DM_VK_GPUPROF_SUM seconds, with one frame in DM_VK_GPUPROF_AUTO
// profiled when DM_VK_GPUPROF is unset), and DM_VK_AB runs switch variants in timed phases with a block each ("A/B phases" below)
#if defined(__ANDROID__)
#include "vka.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>   // PEANUTS: fabs (ab_round_check)

enum { NQ = 8192, DESC = 160 };   // NQ: room for DM_VK_GPUPROF_SPLIT=1 over a frame of ~4,000 draws
enum { NK = 4 };
typedef struct { char k; uint64_t key, pkey; uint32_t n; uint64_t work; } gp_key;   // k: 'v' vertex draw, 'm' mesh draw, 'c' dispatch
typedef struct { uint32_t nv, nm, nc, nk; gp_key key[NK]; uint32_t nq, nfb, nclr, ntess; uint16_t nx[VKA_GPX_N]; const char *tag; } gp_what;   // PEANUTS: nq..tag (vka_gp_count, vka_gp_xfer, vka_gp_tag)
typedef struct { const char *file; int line; int kind; uint64_t draws, passes, ops; char desc[DESC]; gp_what w; } gp_mark;   // kind: 0 barrier, 1 submission start, 2 part start, 3 commit
static gp_mark g_m[NQ]; static int g_n;
static VkQueryPool g_qp; static int g_ok = -1; static double g_tick_ns;
static PFN_vkCmdWriteTimestamp g_write; static PFN_vkCmdResetQueryPool g_reset; static PFN_vkGetQueryPoolResults g_get;
static int g_state;                     // 0 idle, 1 recording the profiled frame, 2 waiting for its last fence
static uint64_t g_frame, g_last_frame, g_fence;   // (g_cb: above, with the notes)
static char g_pass[DESC]; static int g_pass_new;   // the last pass opened (vka_gp_pass), taken by the next mark
static uint64_t g_sub_frame; static int g_sub_frame_set;
int vka_gp_active;                      // marks are taken (read by vka_barrier)
static int g_split;                     // DM_VK_GPUPROF_SPLIT of the profiled frame
int vka_gp_split(void) { return vka_gp_active ? g_split : 0; }
static gp_what g_w;                     // what the open step recorded so far
void vka_gp_note(char k, uint64_t key, uint64_t pkey, uint64_t work) {
    if (!vka_gp_active) return;
    if (k == 'm') g_w.nm++; else if (k == 'c') g_w.nc++; else g_w.nv++;
    uint32_t i = 0; while (i < g_w.nk && !(g_w.key[i].k == k && g_w.key[i].key == key && g_w.key[i].pkey == pkey)) i++;
    if (i == g_w.nk) { if (g_w.nk == NK) return; g_w.key[g_w.nk++] = (gp_key){k, key, pkey, 0, 0}; }
    g_w.key[i].n++; g_w.key[i].work += work;
    if (vka_acct_on()) vka_acct_note(k, work);   // PEANUTS(plus)
}
static void what_str(const gp_what *w, char *o, size_t on) {
    size_t n = (size_t)snprintf(o, on, "; %uv %um %uc", w->nv, w->nm, w->nc);
    gp_key k[NK]; memcpy(k, w->key, sizeof k);
    for (uint32_t a = 0; a < w->nk; a++) for (uint32_t b = a + 1; b < w->nk; b++) if (k[b].n > k[a].n) { gp_key t = k[a]; k[a] = k[b]; k[b] = t; }
    for (uint32_t a = 0; a < w->nk && a < 2 && n < on; a++)
        n += (size_t)snprintf(o + n, on - n, " %c %016llx/%016llx x%u (%llu %s)", k[a].k, (unsigned long long)k[a].key, (unsigned long long)k[a].pkey, k[a].n,
                              (unsigned long long)k[a].work, k[a].k == 'v' ? "vertices" : "workgroups");
    if (w->nk == NK && n < on) snprintf(o + n, on - n, " +more");
}
// PEANUTS begin: what else the open step recorded (vka.h): transfers by command, occlusion queries, feedback-loop draws, clears in a pass, tessellated draws, the host's own work
static const char *const gpx_name[VKA_GPX_N] = {"copy buffer", "update buffer", "fill buffer", "buffer to image", "image to buffer", "copy image", "blit", "resolve", "clear colour image", "clear depth image"};
static VkCommandBuffer g_cb;
void vka_gp_xfer(VkCommandBuffer cb, int kind) { if (vka_gp_active && cb == g_cb && kind >= 0 && kind < VKA_GPX_N && g_w.nx[kind] < 0xffff) g_w.nx[kind]++; }
void vka_gp_count(char k) {
    if (!vka_gp_active) return;
    if (k == 'q') g_w.nq++; else if (k == 'f') g_w.nfb++; else if (k == 'k') g_w.nclr++; else if (k == 't') g_w.ntess++;
}
void vka_gp_tag(const char *tag) { if (vka_gp_active) g_w.tag = tag; }
// PEANUTS: a tag made at run time (a shader key in it), kept for the run: the summary reads tags after the frame's fence. At most 512 distinct, then "(more)"
uint64_t vka_gp_frame_id(void) { return g_frame; }   // PEANUTS: the frame being profiled (vka_memu_draw.inc mrb_copy)
void vka_memu_gp_frame_done(uint64_t frame); void vka_memu_gp_print(const char *label, double frames);   // PEANUTS: vka_memu_draw.inc
const char *vka_gp_intern(const char *s) {
    static char pool[512][80]; static int n;
    for (int i = 0; i < n; i++) if (!strcmp(pool[i], s)) return pool[i];
    if (n == 512) return "(more tags than the profile keeps)";
    snprintf(pool[n], sizeof pool[n], "%s", s); return pool[n++];
}
static void extra_str(const gp_what *w, char *o, size_t on) {   // the step's notes past what_str's, for the step lines
    size_t n = 0; o[0] = 0;
    if (w->tag && n < on) n += (size_t)snprintf(o + n, on - n, "; host %s", w->tag);
    if (w->nq && n < on) n += (size_t)snprintf(o + n, on - n, "; %u occlusion queries", w->nq);
    if (w->nfb && n < on) n += (size_t)snprintf(o + n, on - n, "; %u feedback-loop draws (system memory on a tiler)", w->nfb);
    if (w->nclr && n < on) n += (size_t)snprintf(o + n, on - n, "; %u clears in the pass", w->nclr);
    if (w->ntess && n < on) n += (size_t)snprintf(o + n, on - n, "; %u tessellated draws", w->ntess);
    for (int i = 0; i < VKA_GPX_N && n < on; i++) if (w->nx[i]) n += (size_t)snprintf(o + n, on - n, "; %s x%u", gpx_name[i], w->nx[i]);
}
// PEANUTS end

void vka_gp_sub_frame(uint64_t f) { g_sub_frame = f; g_sub_frame_set = 1; }   // the replay worker: the game frame of the submission it replays next
static int init(void) {
    if (g_ok >= 0) return g_ok;
    g_ok = 0;
    g_write = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp"); g_reset = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
    g_get = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    PFN_vkCreateQueryPool create = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
    VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = NQ};
    if (!g_write || !g_reset || !g_get || !create || create(V.dev, &ci, NULL, &g_qp) || V.props.limits.timestampPeriod <= 0) { VRED("gpu prof: no timestamp query pool"); return 0; }
    g_tick_ns = V.props.limits.timestampPeriod; g_ok = 1;
    return 1;
}
static void mark(VkCommandBuffer cb, int kind, const char *file, int line) {
    if (g_n >= NQ) return;
    gp_mark *m = &g_m[g_n]; m->file = file; m->line = line; m->kind = kind;
    uint64_t sk, di, pi; vka_draw_stats(&m->draws, &sk, &di, &pi); (void)sk; (void)di; (void)pi;
    extern uint64_t vka_n_rp; m->passes = vka_n_rp; uint64_t subs, rec; vka_exec_counts(&m->ops, &subs, &rec);
    if (g_pass_new) { memcpy(m->desc, g_pass, DESC); g_pass_new = 0; } else m->desc[0] = 0;
    m->w = g_w; memset(&g_w, 0, sizeof g_w);
    vka_enc_sync();
    vka_acct_mark(cb, (uint32_t)g_n, kind);   // PEANUTS(plus): DM_VK_ACCT: the step's queries end here, the next one's begin
    g_write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, (uint32_t)g_n);
    g_n++;
}
void vka_gp_mark(VkCommandBuffer cb, const char *file, int line) { if (cb == g_cb) mark(cb, 0, file, line); }
void vka_gp_pass(const char *desc) { if (vka_gp_active) { snprintf(g_pass, DESC, "%s", desc); g_pass_new = 1; } }
void vka_gp_part(VkCommandBuffer cb) { if (!vka_gp_active) return; g_cb = cb; mark(cb, 2, "part", 0); }
void vka_gp_part_end(VkCommandBuffer cb) { if (vka_gp_active && cb == g_cb) mark(cb, 4, "part end", 0); }   // PEANUTS(plus): DM_VK_ACCT: a part's last step ends in its own command buffer

typedef struct step_ { int i; double ms; } step;
// DM_VK_GPUPROF_SPLIT: the draw steps' time by draw key, above each pass shape's floor (its cheapest step with draws: the split's own load / store)
typedef struct { char k; uint64_t key, pkey; uint32_t n; uint64_t work; double ms, over; } sp_key;
static int sp_by_over(const void *a, const void *b) { double d = ((const sp_key *)b)->over - ((const sp_key *)a)->over; return d > 0 ? 1 : d < 0 ? -1 : 0; }
static void split_report(const struct step_ *s, int ns);
static int by_ms(const void *a, const void *b) { double d = ((const step *)b)->ms - ((const step *)a)->ms; return d > 0 ? 1 : d < 0 ? -1 : 0; }
// PEANUTS begin: Summary. Every profiled frame's steps also go into a table kept across frames (agg_frame), and every DM_VK_GPUPROF_SUM seconds (live; default 30, 0 = off)
// the log gets one "gpu sum" block over the frames profiled in that window: the frame's GPU time by kind (render passes, dispatches, clears / copies, steps with nothing
// recorded), then the costliest rows by GPU ms a frame: render passes by shape (size and layers, each attachment's VkFormat with its load and store: C clear, L load,
// D don't care; S store, - don't care; x<n> samples), with their draws, occlusion queries and feedback-loop draws (Turnip renders those passes in system memory);
// dispatches by compute shader; the host's own work by name (the upscalers: vka_gp_tag); transfers by Vulkan command. Unset, DM_VK_GPUPROF profiles one frame in
// DM_VK_GPUPROF_AUTO (live; default 120 with the profile's vk_opt gpu_summary, else 0 = none) for the summary only, without the per-frame lines: one stall-free set of timestamps after barriers the replay records
// anyway, and the command encoder thread off for that frame's recording
enum { NAGG = 768, AKEY = DESC + 48 };
typedef struct { uint64_t h; char key[AKEY]; char kind; double ms, ms_max; uint64_t n, draws, nq, nfb, nclr, ntess; } agg_t;   // kind: 'p' pass, 'c' dispatch, 'h' host, 'x' transfer, 'b' other
static agg_t g_agg[NAGG]; static int g_nagg; static uint64_t g_agg_frames, g_agg_drop, g_agg_t0, g_agg_f0;
static double g_agg_tot, g_agg_kind[5], g_agg_fmin = 1e9, g_agg_fmax; static uint64_t g_agg_npass, g_agg_draws, g_agg_xn[VKA_GPX_N]; static double g_agg_xms[VKA_GPX_N];
static int g_quiet;   // the profiled frame is the summary's only (DM_VK_GPUPROF unset): no per-frame lines
static int g_split_quiet;   // PEANUTS(plus): split_report for the accounting only (no lines)
static uint64_t agg_hash(const char *s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ull; } return h; }
static agg_t *agg_get(char kind, const char *key) {
    uint64_t h = agg_hash(key) ^ (uint64_t)kind;
    for (int i = 0; i < g_nagg; i++) if (g_agg[i].h == h && g_agg[i].kind == kind && !strcmp(g_agg[i].key, key)) return &g_agg[i];
    if (g_nagg == NAGG) { g_agg_drop++; return NULL; }
    agg_t *a = &g_agg[g_nagg++]; memset(a, 0, sizeof *a); a->h = h; a->kind = kind; snprintf(a->key, AKEY, "%s", key);
    return a;
}
static void agg_frame(const step *s, int ns) {   // the steps of one profiled frame, in GPU order
    double tot = 0;
    vka_acct_frame_begin();   // PEANUTS(plus)
    for (int k = 0; k < ns; k++) {
        const gp_mark *a = &g_m[s[k].i - 1], *b = &g_m[s[k].i]; const gp_what *w = &b->w; double ms = s[k].ms;
        char key[AKEY]; char kind; int ki;
        uint32_t nx = 0; for (int i = 0; i < VKA_GPX_N; i++) nx += w->nx[i];
        if (w->tag) { kind = 'h'; ki = 1; snprintf(key, sizeof key, "%s", w->tag); }
        else if (b->passes > a->passes) { kind = 'p'; ki = 0; snprintf(key, sizeof key, "%s", b->desc[0] ? b->desc : "(a pass begun in an earlier step)"); if (w->nfb) { size_t l = strlen(key); snprintf(key + l, sizeof key - l, " [feedback loop: system memory]"); } g_agg_npass += b->passes - a->passes; }
        else if (!strncmp(b->file, "vka_memu_draw.inc", 17)) { kind = 'c'; ki = 1; snprintf(key, sizeof key, "mesh draws through compute: %s", strstr(b->file, "(last)") ? "the batch's last step (mesh dispatches)" : "a batch step (setup, task, distribution)"); }
        else if (w->nc) { kind = 'c'; ki = 1; if (w->nk == 1) snprintf(key, sizeof key, "%016llx", (unsigned long long)w->key[0].key); else snprintf(key, sizeof key, "%u dispatches, most %016llx", w->nc, (unsigned long long)w->key[0].key); }
        else if (nx || b->ops > a->ops || b->draws > a->draws) {
            kind = 'x'; ki = 2; size_t n = (size_t)snprintf(key, sizeof key, "%s:%d", b->file, b->line);
            for (int i = 0; i < VKA_GPX_N && n < sizeof key; i++) if (w->nx[i]) n += (size_t)snprintf(key + n, sizeof key - n, " %s", gpx_name[i]);
            if (nx) { double per = ms / nx; for (int i = 0; i < VKA_GPX_N; i++) if (w->nx[i]) { g_agg_xn[i] += w->nx[i]; g_agg_xms[i] += per * w->nx[i]; } }
        } else { kind = 'b'; ki = 3; snprintf(key, sizeof key, "%s:%d", b->file, b->line); }
        g_agg_kind[ki] += ms; tot += ms;
        g_agg_draws += b->draws - a->draws;
        agg_t *g = agg_get(kind, key);
        vka_acct_step(g ? (int)(g - g_agg) : -1, (uint32_t)s[k].i, kind, key, ms);   // PEANUTS(plus): DM_VK_ACCT
        if (kind == 'c' && w->nk == 1 && strncmp(b->file, "vka_memu_draw.inc", 17)) vka_acct_key_ms('c', w->key[0].key, ms, 0);
        if (kind == 'h' && !strncmp(key, "mesh compute ", 13)) { const char *sp = strrchr(key, ' '); if (sp && strlen(sp + 1) == 16) vka_acct_key_ms('c', strtoull(sp + 1, NULL, 16), ms, 0); }   // the mesh emulation's dispatches, by task / mesh shader
        if (!g) continue;
        g->ms += ms; if (ms > g->ms_max) g->ms_max = ms; g->n++; g->draws += b->draws - a->draws; g->nq += w->nq; g->nfb += w->nfb; g->nclr += w->nclr; g->ntess += w->ntess;
    }
    g_agg_tot += tot; g_agg_frames++; if (tot < g_agg_fmin) g_agg_fmin = tot; if (tot > g_agg_fmax) g_agg_fmax = tot;
}
static int agg_by_ms(const void *x, const void *y) { double d = (*(const agg_t *const *)y)->ms - (*(const agg_t *const *)x)->ms; return d > 0 ? 1 : d < 0 ? -1 : 0; }
static void agg_reset(uint64_t now, uint64_t frame) {
    g_nagg = 0; g_agg_frames = g_agg_drop = 0; g_agg_tot = 0; memset(g_agg_kind, 0, sizeof g_agg_kind); g_agg_fmin = 1e9; g_agg_fmax = 0; g_agg_npass = g_agg_draws = 0;
    memset(g_agg_xn, 0, sizeof g_agg_xn); memset(g_agg_xms, 0, sizeof g_agg_xms); g_agg_t0 = now; g_agg_f0 = frame;
    vka_acct_rows_reset();   // PEANUTS(plus)
}
// One summary block (label: the window, or an A/B phase)
static void agg_print(const char *label, uint64_t frame, int lim) {   // lim: rows at most
    if (!g_agg_frames) return;
    double nf = (double)g_agg_frames;
    VLOG("gpu sum %s: frames %llu-%llu, %llu profiled: GPU %.2f ms a frame (min %.2f, max %.2f): render passes %.2f (%.1f a frame), dispatches and host work (upscalers) %.2f, clears / copies %.2f, "
         "steps with nothing recorded %.2f; %.0f draws a frame%s", label, (unsigned long long)g_agg_f0, (unsigned long long)frame, (unsigned long long)g_agg_frames, g_agg_tot / nf, g_agg_fmin, g_agg_fmax,
         g_agg_kind[0] / nf, g_agg_npass / nf, g_agg_kind[1] / nf, g_agg_kind[2] / nf, g_agg_kind[3] / nf, g_agg_draws / nf, g_agg_drop ? " (rows past the table's room dropped)" : "");
    static agg_t *o[NAGG]; int n = 0;
    for (int i = 0; i < g_nagg; i++) o[n++] = &g_agg[i];
    qsort(o, (size_t)n, sizeof *o, agg_by_ms);
    int shown = 0; double cum = 0;
    for (int k = 0; k < n && shown < lim; k++) {
        const agg_t *g = o[k]; cum += g->ms;
        const char *kn = g->kind == 'p' ? "pass" : g->kind == 'c' ? "dispatch" : g->kind == 'h' ? "host" : g->kind == 'x' ? "transfer" : "other";
        char ex[200]; size_t en = 0; ex[0] = 0;
        if (g->draws && en < sizeof ex) en += (size_t)snprintf(ex + en, sizeof ex - en, ", %.0f draws each", (double)g->draws / g->n);
        if (g->nq && en < sizeof ex) en += (size_t)snprintf(ex + en, sizeof ex - en, ", %.0f occlusion queries each", (double)g->nq / g->n);
        if (g->nfb && en < sizeof ex) en += (size_t)snprintf(ex + en, sizeof ex - en, ", %.1f feedback-loop draws each (their pass in system memory on a tiler)", (double)g->nfb / g->n);
        if (g->nclr && en < sizeof ex) en += (size_t)snprintf(ex + en, sizeof ex - en, ", %.1f clears in the pass each", (double)g->nclr / g->n);
        if (g->ntess && en < sizeof ex) en += (size_t)snprintf(ex + en, sizeof ex - en, ", %.0f tessellated draws each", (double)g->ntess / g->n);
        VLOG("gpu sum %s: #%d %.2f ms a frame (%.0f %%, %.0f %% cumulative), %.1f a frame, %.3f ms each (max %.3f): %s %s%s", label, k + 1, g->ms / nf, 100 * g->ms / g_agg_tot, 100 * cum / g_agg_tot,
             g->n / nf, g->ms / g->n, g->ms_max, kn, g->key, ex);
        shown++;
    }
    char xl[900]; size_t xn = 0; xl[0] = 0;
    for (int i = 0; i < VKA_GPX_N && xn < sizeof xl; i++) if (g_agg_xn[i]) xn += (size_t)snprintf(xl + xn, sizeof xl - xn, " %s %.1f a frame %.3f ms;", gpx_name[i], g_agg_xn[i] / nf, g_agg_xms[i] / nf);
    VLOG("gpu sum %s: transfers by command (a step's time shared by its commands):%s", label, xn ? xl : " none");
    vka_memu_gp_print(label, nf);   // PEANUTS
    if (vka_acct_on()) {   // PEANUTS(plus): DM_VK_ACCT: the accounting's block over the same rows
        static int ri[NAGG]; static const char *rk[NAGG]; static char rc[NAGG]; static double rm[NAGG];
        for (int k = 0; k < n; k++) { ri[k] = (int)(o[k] - g_agg); rk[k] = o[k]->key; rc[k] = o[k]->kind; rm[k] = o[k]->ms; }
        uint64_t now_ns(void); double wall = frame > g_agg_f0 ? (now_ns() - g_agg_t0) / 1e6 / (double)(frame - g_agg_f0) : 0;
        vka_acct_print(label, nf, n, ri, rk, rc, rm, wall, g_agg_tot / nf);
    }
}
// PEANUTS end
static void report(void) {
    static uint64_t t[NQ];
    if (g_get(V.dev, g_qp, 0, (uint32_t)g_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT)) { VLOG("gpu prof: frame %llu: results not ready", (unsigned long long)g_frame); return; }
    static step s[NQ]; int ns = 0; double tot = 0, pass = 0, xfer = 0, disp = 0, bare = 0, first = 0; int npass = 0, ndisp = 0;
    for (int i = 1; i < g_n; i++) {
        if (g_m[i].kind == 1 || g_m[i].kind == 2) { if (t[i] > t[i - 1]) vka_acct_gap((t[i] - t[i - 1]) * g_tick_ns / 1e6); continue; }   // the gap before a submission or part: the GPU waited for recording
        double ms = t[i] > t[i - 1] ? (t[i] - t[i - 1]) * g_tick_ns / 1e6 : 0;
        tot += ms; s[ns++] = (step){i, ms};
        // a dispatch counts neither as a draw nor as an op: its step is told by what it recorded (vka_gp_note), or it would be taken for a bare barrier
        if (g_m[i].passes > g_m[i - 1].passes) { pass += ms; npass++; } else if (g_m[i].w.nc) { disp += ms; ndisp++; }
        else if (g_m[i].ops > g_m[i - 1].ops || g_m[i].draws > g_m[i - 1].draws) xfer += ms; else bare += ms;
        if (g_m[i - 1].kind == 1) first += ms;
    }
    vka_acct_read((uint32_t)g_n);   // PEANUTS(plus): DM_VK_ACCT: the steps' queries, before the summary takes them
    agg_frame(s, ns);   // PEANUTS: the summary (above)
    vka_memu_gp_frame_done(g_frame);   // PEANUTS: the mesh emulation's workgroups of this frame
    if (g_quiet && g_split && vka_acct_on()) { g_split_quiet = 1; split_report(s, ns); g_split_quiet = 0; }   // PEANUTS(plus): the accounting's shader times
    if (g_quiet) return;   // PEANUTS: DM_VK_GPUPROF_AUTO: the summary only
    VLOG("gpu prof: frame %llu: %d timestamps, %.2f ms GPU: passes %.2f ms (%d), dispatches %.2f ms (%d), clears / copies %.2f ms, steps with nothing recorded (barriers, uploads, writebacks) %.2f ms",
         (unsigned long long)g_frame, g_n, tot, pass, npass, disp, ndisp, xfer, bare);
    if (VKA_ENV("DM_VK_GPUPROF_LIST", 0))   // every step in order
        for (int k = 0; k < ns; k++) { const gp_mark *a = &g_m[s[k].i - 1], *b = &g_m[s[k].i];
            char ws[200], xs[300]; what_str(&b->w, ws, sizeof ws); extra_str(&b->w, xs, sizeof xs);
            VLOG("gpu prof: step #%d %.3f ms: %s:%d, %llu draws, %llu ops%s%s%s%s", s[k].i, s[k].ms, b->file, b->line, (unsigned long long)(b->draws - a->draws),
                 (unsigned long long)(b->ops - a->ops), b->desc[0] ? "; pass " : "", b->desc, ws, xs); }
    if (g_split) split_report(s, ns);   // the steps still in GPU order
    qsort(s, (size_t)ns, sizeof *s, by_ms);
    for (int k = 0; k < ns && k < 16; k++) {
        const gp_mark *a = &g_m[s[k].i - 1], *b = &g_m[s[k].i];
        char ws[200], xs[300]; what_str(&b->w, ws, sizeof ws); extra_str(&b->w, xs, sizeof xs);
        VLOG("gpu prof:  #%d %.3f ms: %s:%d, %llu draws, %llu passes, %llu ops%s%s%s%s", s[k].i, s[k].ms, b->file, b->line, (unsigned long long)(b->draws - a->draws),
             (unsigned long long)(b->passes - a->passes), (unsigned long long)(b->ops - a->ops), b->desc[0] ? "; pass " : "", b->desc, ws, xs);
    }
    {   // the dispatch steps by compute shader, and the draw steps by kind (vertex only, with mesh draws)
        struct { uint64_t key; int n; double ms; uint64_t wg; } cs[48]; int ncs = 0; double vms = 0, mms = 0, cms = 0; int nvs = 0, nms = 0;
        for (int k = 0; k < ns; k++) { const gp_what *w = &g_m[s[k].i].w;
            if (w->nm) { mms += s[k].ms; nms++; } else if (w->nv) { vms += s[k].ms; nvs++; }
            if (w->nc == 1 && !w->nv && !w->nm) { int j = 0; cms += s[k].ms; while (j < ncs && cs[j].key != w->key[0].key) j++;
                if (j == ncs) { if (ncs == 48) continue; cs[ncs++] = (typeof(cs[0])){w->key[0].key, 0, 0, 0}; }
                cs[j].n++; cs[j].ms += s[k].ms; cs[j].wg += w->key[0].work; } }
        for (int a = 0; a < ncs; a++) for (int b = a + 1; b < ncs; b++) if (cs[b].ms > cs[a].ms) { typeof(cs[0]) t = cs[a]; cs[a] = cs[b]; cs[b] = t; }
        char line[1400]; size_t ln = 0; line[0] = 0;
        for (int j = 0; j < ncs && j < 16 && ln < sizeof line; j++) ln += (size_t)snprintf(line + ln, sizeof line - ln, " %016llx %dx %.2fms (%llu wg);", (unsigned long long)cs[j].key, cs[j].n, cs[j].ms, (unsigned long long)cs[j].wg);
        VLOG("gpu prof: steps with mesh draws %.2f ms (%d), vertex draws only %.2f ms (%d), single dispatches %.2f ms; by compute shader:%s", mms, nms, vms, nvs, cms, line);
    }
    // by barrier site: count and time
    struct { const char *f; int l; int n; double ms; } site[64]; int nsite = 0;
    for (int k = 0; k < ns; k++) { const gp_mark *b = &g_m[s[k].i]; int j = 0;
        while (j < nsite && !(site[j].l == b->line && site[j].f == b->file)) j++;
        if (j == nsite) { if (nsite == 64) continue; site[nsite++] = (typeof(site[0])){b->file, b->line, 0, 0}; }
        site[j].n++; site[j].ms += s[k].ms; }
    char line[1200]; size_t ln = 0; line[0] = 0;
    for (int j = 0; j < nsite && ln < sizeof line; j++) ln += (size_t)snprintf(line + ln, sizeof line - ln, " %s:%d %dx %.2fms;", site[j].f, site[j].l, site[j].n, site[j].ms);
    VLOG("gpu prof: by site:%s", line);
}
// PEANUTS begin: A/B phases (DM_VK_AB, read at the first submission; for a phone run with no one at the controls). DM_VK_AB=<name>:<KEY>=<value>,...;<name>:...
// lists variants (a variant may set nothing: the run's own switches); from DM_VK_AB_START seconds into the run (default 90) the replay sets each variant's switches in turn
// through the live control's queue (vka_ctl.c dm_gfx_ctl_env, applied at the next frame boundary; a key another variant sets and this one does not goes back to the run's
// own value), DM_VK_AB_S seconds a phase (default 20), for DM_VK_AB_ROUNDS rounds (default 3: A B C A B C ...; alternating cancels the phone's slow drift in heat). Each
// phase skips its first DM_VK_AB_WARM seconds (default 4) and logs an "ab phase" line: frames a second, the frames' GPU busy time p50 / p90 (the frame statistics' own,
// mtl_gpu_ms), draws a frame, then its own "gpu sum" block (the profile takes a frame in DM_VK_GPUPROF_AUTO_AB, default 20, while phases run). A phase under
// DM_VK_AB_MIN_DRAWS draws a frame (default 300: a menu, a load, a movie) is logged and not counted. After every round an "ab round" line, at the end "ab result" lines
// with each variant's medians over its counted phases. Only switches read live take effect (VKA_ENV call sites; vka_ctl.c's table says which need a restart)
void dm_gfx_ctl_env(const char *key, const char *val);   // vka_ctl.c
uint64_t now_ns(void); double mtl_gpu_ms(uint64_t f); uint64_t vka_frame(void);
enum { AB_NV = 8, AB_NK = 24, AB_NR = 16, AB_NG = 8192 };
static struct {
    int state;   // 0 not read, 1 waiting to start, 2 running, 3 done, -1 off
    int nv, nk, cur, round, rounds; char name[AB_NV][32]; char key[AB_NK][64]; char orig[AB_NK][128]; int has_orig[AB_NK];
    char val[AB_NV][AB_NK][128]; uint8_t sets[AB_NV][AB_NK];
    uint64_t t_start, t_phase, f_count0, d_count0, t_count0; int counting; double gpu[AB_NG]; int ng; uint64_t f_seen;
    double res[AB_NV][AB_NR][5];   // fps, GPU p50, counted, draws a frame, GPU ms per 1,000 draws
} AB;
static int ab_cmp(const void *a, const void *b) { double d = *(const double *)a - *(const double *)b; return d > 0 ? 1 : d < 0 ? -1 : 0; }
static double ab_pct(double *v, int n, int p) { if (!n) return 0; qsort(v, (size_t)n, sizeof *v, ab_cmp); int i = (n - 1) * p / 100; return v[i]; }
static void ab_parse(void) {
    char spec[1024]; AB.state = -1;
    if (!vka_env_str("DM_VK_AB", spec, sizeof spec)) return;
    char *save = NULL;
    for (char *v = strtok_r(spec, ";", &save); v && AB.nv < AB_NV; v = strtok_r(NULL, ";", &save)) {
        while (*v == ' ') v++;
        char *c = strchr(v, ':'); if (c) *c = 0;
        int vi = AB.nv++; snprintf(AB.name[vi], sizeof AB.name[vi], "%s", *v ? v : "?");
        if (!c) continue;
        char *s2 = NULL; int last = -1;   // last: the key of the pair before (a part without "=" goes on its value after a comma: DM_VK_SKIP_FS=<key>,<key>)
        for (char *kv = strtok_r(c + 1, ",", &s2); kv; kv = strtok_r(NULL, ",", &s2)) {
            while (*kv == ' ') kv++;
            char *eq = strchr(kv, '=');
            if (!eq && last >= 0 && *kv) { size_t l = strlen(AB.val[vi][last]); snprintf(AB.val[vi][last] + l, sizeof AB.val[vi][last] - l, ",%s", kv); continue; }
            if (!eq || eq == kv) continue; *eq = 0;
            int k = 0; while (k < AB.nk && strcmp(AB.key[k], kv)) k++;
            if (k == AB.nk) { if (AB.nk == AB_NK) continue; AB.nk++; snprintf(AB.key[k], sizeof AB.key[k], "%s", kv);
                              AB.has_orig[k] = vka_env_str(kv, AB.orig[k], sizeof AB.orig[k]); }
            snprintf(AB.val[vi][k], sizeof AB.val[vi][k], "%s", eq + 1); AB.sets[vi][k] = 1; last = k;
        }
    }
    if (AB.nv < 2) { if (AB.nv) VRED("DM_VK_AB: fewer than two variants (<name>:<KEY>=<value>,...;<name>:...): off"); AB.nv = 0; return; }
    AB.rounds = VKA_ENV("DM_VK_AB_ROUNDS", 3); if (AB.rounds < 1) AB.rounds = 1; if (AB.rounds > AB_NR) AB.rounds = AB_NR;
    AB.state = 1; AB.t_start = now_ns();
    char b[900]; size_t n = 0; b[0] = 0;
    for (int v = 0; v < AB.nv && n < sizeof b; v++) { n += (size_t)snprintf(b + n, sizeof b - n, "%s %s:", v ? ";" : "", AB.name[v]);
        for (int k = 0; k < AB.nk && n < sizeof b; k++) if (AB.sets[v][k]) n += (size_t)snprintf(b + n, sizeof b - n, " %s=%s", AB.key[k], AB.val[v][k]); }
    VLOG("ab: %d variants (%s), %d rounds of %d s phases (the first %d s of each not counted), from %d s into the run (DM_VK_AB, DM_VK_AB_S, DM_VK_AB_WARM, DM_VK_AB_ROUNDS, DM_VK_AB_START)",
         AB.nv, b, AB.rounds, VKA_ENV("DM_VK_AB_S", 20), VKA_ENV("DM_VK_AB_WARM", 4), VKA_ENV("DM_VK_AB_START", 90));
}
static void ab_set(int v) {   // v < 0: the run's own values
    for (int k = 0; k < AB.nk; k++) dm_gfx_ctl_env(AB.key[k], v >= 0 && AB.sets[v][k] ? AB.val[v][k] : AB.has_orig[k] ? AB.orig[k] : "");
}
static uint64_t ab_draws(void) { uint64_t d = 0, sk, di, pi; vka_draw_stats(&d, &sk, &di, &pi); return d; }
static void ab_phase_end(uint64_t now, uint64_t frame) {
    double s = AB.counting ? (now - AB.t_count0) / 1e9 : 0, nf = AB.counting && frame > AB.f_count0 ? (double)(frame - AB.f_count0) : 0;
    double dpf = nf ? (ab_draws() - AB.d_count0) / nf : 0, fps = s > 0 ? nf / s : 0;
    int ng = AB.ng; double p90 = ab_pct(AB.gpu, ng, 90), p50 = ab_pct(AB.gpu, ng, 50);
    int ok = nf > 0 && ng > 0 && dpf >= VKA_ENV("DM_VK_AB_MIN_DRAWS", 300);
    double *r = AB.res[AB.cur][AB.round]; r[0] = fps; r[1] = p50; r[2] = ok; r[3] = dpf; r[4] = dpf > 0 ? p50 * 1000.0 / dpf : 0;
    VLOG("ab phase: round %d %s: %.1f s counted, %.1f fps, GPU busy p50/p90 %.1f/%.1f ms (%d frames), %.0f draws a frame, %.2f ms of GPU per 1,000 draws%s", AB.round + 1, AB.name[AB.cur], s, fps,
         p50, p90, ng, dpf, r[4], ok ? "" : " (not counted: too few draws or frames, a menu or a load)");
    char lb[64]; snprintf(lb, sizeof lb, "ab %s r%d", AB.name[AB.cur], AB.round + 1);
    agg_print(lb, frame, VKA_ENV("DM_VK_AB_ROWS", 12)); agg_reset(now, frame);
}
// PEANUTS: a round's phases are compared only when the scene stayed the same: a phase whose draws a frame differ from the round's median by more than DM_VK_AB_DRAW_TOL
// percent (live; default 25) is not counted (a load, a cutscene, the camera turned). The result line also gives each variant's GPU time per 1,000 draws and its change
// against the first variant (the base), over the phases both have counted in the same rounds
static void ab_round_check(int r) {
    double d[AB_NV]; int n = 0;
    for (int v = 0; v < AB.nv; v++) if (AB.res[v][r][2]) d[n++] = AB.res[v][r][3];
    double med = ab_pct(d, n, 50), tol = VKA_ENVF("DM_VK_AB_DRAW_TOL", 25) / 100.0;
    for (int v = 0; v < AB.nv; v++) { double *x = AB.res[v][r];
        if (x[2] && med > 0 && fabs(x[3] - med) > tol * med) { x[2] = 0; VLOG("ab round %d %s: not counted: %.0f draws a frame against the round's median %.0f (DM_VK_AB_DRAW_TOL)", r + 1, AB.name[v], x[3], med); } }
}
static void ab_report(int upto) {   // the medians over the counted phases of rounds 0..upto
    for (int v = 0; v < AB.nv; v++) {
        double f[AB_NR], g[AB_NR], k[AB_NR], rel[AB_NR], relk[AB_NR]; int n = 0, nr = 0;
        for (int r = 0; r <= upto; r++) if (AB.res[v][r][2]) {
            f[n] = AB.res[v][r][0]; g[n] = AB.res[v][r][1]; k[n] = AB.res[v][r][4]; n++;
            if (v && AB.res[0][r][2] && AB.res[0][r][1] > 0 && AB.res[0][r][4] > 0) { rel[nr] = 100 * (AB.res[v][r][1] / AB.res[0][r][1] - 1); relk[nr] = 100 * (AB.res[v][r][4] / AB.res[0][r][4] - 1); nr++; }
        }
        char vs[120] = ""; if (v && nr) snprintf(vs, sizeof vs, "; against %s in the same rounds: GPU %+.1f %%, per 1,000 draws %+.1f %% (%d rounds)", AB.name[0], ab_pct(rel, nr, 50), ab_pct(relk, nr, 50), nr);
        VLOG("ab %s: %s: %.1f fps, GPU busy p50 %.1f ms, %.2f ms per 1,000 draws (medians of %d counted phases)%s", upto + 1 == AB.rounds ? "result" : "round", AB.name[v], ab_pct(f, n, 50), ab_pct(g, n, 50),
             ab_pct(k, n, 50), n, vs);
    }
}
static void ab_tick(uint64_t frame) {
    if (AB.state == 0) ab_parse();
    if (AB.state <= 0 || AB.state == 3) return;
    uint64_t now = now_ns();
    if (AB.state == 1) {
        if (now - AB.t_start < (uint64_t)VKA_ENV("DM_VK_AB_START", 90) * 1000000000ull) return;
        AB.state = 2; AB.cur = 0; AB.round = 0; ab_set(0); AB.t_phase = now; AB.counting = 0; AB.ng = 0; AB.f_seen = frame;
        VLOG("ab: phase round 1 %s begins at frame %llu", AB.name[0], (unsigned long long)frame);
        return;
    }
    // the frames' GPU busy time, a few frames late (as the pace line takes it); a frame's value is -1 until all of it is in
    if (AB.counting) for (; AB.f_seen + 8 < frame; AB.f_seen++) { double g = mtl_gpu_ms(AB.f_seen); if (g >= 0 && AB.ng < AB_NG) AB.gpu[AB.ng++] = g; }
    else AB.f_seen = frame;
    uint64_t warm = (uint64_t)VKA_ENV("DM_VK_AB_WARM", 4) * 1000000000ull, len = (uint64_t)VKA_ENV("DM_VK_AB_S", 20) * 1000000000ull;
    if (!AB.counting && now - AB.t_phase >= warm) { AB.counting = 1; AB.t_count0 = now; AB.f_count0 = frame; AB.d_count0 = ab_draws(); AB.f_seen = frame; AB.ng = 0; agg_reset(now, frame); }
    if (now - AB.t_phase < len) return;
    ab_phase_end(now, frame);
    if (++AB.cur == AB.nv) { AB.cur = 0; ab_round_check(AB.round); ab_report(AB.round); if (++AB.round == AB.rounds) { AB.state = 3; ab_set(-1); VLOG("ab: done at frame %llu; the run's own switches again", (unsigned long long)frame); return; } }
    ab_set(AB.cur); AB.t_phase = now; AB.counting = 0; AB.ng = 0;
    VLOG("ab: phase round %d %s begins at frame %llu", AB.round + 1, AB.name[AB.cur], (unsigned long long)frame);
}
static int ab_running(void) { return AB.state == 2; }
// The summary's window (DM_VK_GPUPROF_SUM seconds) and the A/B phases: every submission start
static void sum_tick(uint64_t frame) {
    static uint64_t last_f = ~0ull; if (frame == last_f) return; last_f = frame;
    ab_tick(frame);
    if (ab_running()) return;   // (each phase has its own block)
    uint64_t now = now_ns(); int win = VKA_ENV("DM_VK_GPUPROF_SUM", 30);
    if (!g_agg_t0) { agg_reset(now, frame); return; }
    if (win <= 0 || now - g_agg_t0 < (uint64_t)win * 1000000000ull) return;
    char lb[32]; snprintf(lb, sizeof lb, "%ds", win);
    agg_print(lb, frame, VKA_ENV("DM_VK_GPUPROF_SUM_ROWS", 24)); agg_reset(now, frame);
}
// PEANUTS end
// mtl_sub_begin, after the command buffer begins: arms the profile at a new frame, reports a finished one
void vka_gp_sub_begin(VkCommandBuffer cb, uint64_t frame) {
    if (g_sub_frame_set) frame = g_sub_frame;
    sum_tick(frame);   // PEANUTS: the summary and the A/B phases
    if (g_state == 2 && vka_done() >= g_fence) { report(); g_state = 0; }
    if (g_state == 1 && frame != g_frame) { g_state = 2; vka_gp_active = 0; g_cb = VK_NULL_HANDLE; }
    if (g_state == 2 && vka_done() >= g_fence) { report(); g_state = 0; }
    if (g_state == 0) {
        int every = VKA_ENV("DM_VK_GPUPROF", 0); g_quiet = every <= 0;   // PEANUTS: unset, one frame in DM_VK_GPUPROF_AUTO for the summary (above)
        if (g_quiet) every = ab_running() ? VKA_ENV("DM_VK_GPUPROF_AUTO_AB", 20) : VKA_ENV("DM_VK_GPUPROF_AUTO", vka_opt(VKA_OPT_GPU_SUMMARY) || vka_acct_on() ? 120 : 0);
        if (every <= 0 || frame == g_frame || (g_last_frame && frame < g_last_frame + (uint64_t)every) || !init()) return;
        g_state = 1; g_frame = g_last_frame = frame; g_n = 0; vka_gp_active = 1; g_pass_new = 0; memset(&g_w, 0, sizeof g_w);
        g_split = VKA_ENV("DM_VK_GPUPROF_SPLIT", 0); if (g_split < 0) g_split = 0;
        g_reset(cb, g_qp, 0, NQ);
        vka_acct_reset(cb);   // PEANUTS(plus)
    }
    if (g_state == 1) { g_cb = cb; mark(cb, 1, "submission", 0); }
}
void vka_gp_commit(VkCommandBuffer cb, uint64_t fence) { if (g_state == 1 && cb == g_cb) { mark(cb, 3, "commit", 0); g_fence = fence; } }
static void split_report(const step *s, int ns) {
#define SVLOG(...) do { if (!g_split_quiet) VLOG(__VA_ARGS__); } while (0)   // PEANUTS(plus): quiet for the accounting
    enum { NSH = 128, NSK = 1024 };
    static char shape[NSH][DESC]; static double floor_ms[NSH], shape_ms[NSH]; static int shape_n[NSH], shape_d[NSH]; int nsh = 0;
    static int sh_of[NQ];
    const char *cur = "";   // the pass shape a step belongs to: the last pass desc seen (a split pass opens again with the same desc)
    for (int k = 0; k < ns; k++) {
        const gp_mark *b = &g_m[s[k].i]; sh_of[k] = -1;
        if (b->desc[0]) cur = b->desc;
        if (!(b->w.nv + b->w.nm) || !cur[0]) continue;
        int j = 0; while (j < nsh && strcmp(shape[j], cur)) j++;
        if (j == nsh) { if (nsh == NSH) continue; snprintf(shape[nsh], DESC, "%s", cur); floor_ms[nsh] = 1e9; shape_ms[nsh] = 0; shape_n[nsh] = shape_d[nsh] = 0; nsh++; }
        sh_of[k] = j; shape_n[j]++; shape_d[j] += (int)(b->w.nv + b->w.nm); shape_ms[j] += s[k].ms; if (s[k].ms < floor_ms[j]) floor_ms[j] = s[k].ms;
    }
    static sp_key kk[NSK]; int nk = 0; double tot = 0, over = 0;
    for (int k = 0; k < ns; k++) {
        if (sh_of[k] < 0) continue;
        const gp_what *w = &g_m[s[k].i].w; uint32_t nd = w->nv + w->nm, kn = 0;
        for (uint32_t a = 0; a < w->nk; a++) kn += w->key[a].n;
        if (!kn) continue;
        double ov = s[k].ms - floor_ms[sh_of[k]]; if (ov < 0) ov = 0;
        if (nd == 1 && w->nk == 1) vka_acct_frag(w->key[0].pkey, (uint32_t)s[k].i, shape[sh_of[k]], s[k].ms);   // PEANUTS(plus): DM_VK_ACCT: fragments by pixel shader
        tot += s[k].ms; over += ov; (void)nd;
        for (uint32_t a = 0; a < w->nk; a++) {   // a step of several keys: its time shared by their draws
            const gp_key *g = &w->key[a]; double f = (double)g->n / kn; int j = 0;
            while (j < nk && !(kk[j].k == g->k && kk[j].key == g->key && kk[j].pkey == g->pkey)) j++;
            if (j == nk) { if (nk == NSK) continue; kk[nk++] = (sp_key){g->k, g->key, g->pkey, 0, 0, 0, 0}; }
            kk[j].n += g->n; kk[j].work += g->work; kk[j].ms += s[k].ms * f; kk[j].over += ov * f;
        }
    }
    SVLOG("gpu prof split: frame %llu, %d draws a step at most: draw steps %.2f ms, %.2f ms above the floors; %d pass shapes:", (unsigned long long)g_frame, g_split, tot, over, nsh);
    for (int j = 0; j < nsh; j++)
        SVLOG("gpu prof split:  shape %s: %d steps, %d draws, %.2f ms, floor %.3f ms a step, %.2f ms above it", shape[j], shape_n[j], shape_d[j], shape_ms[j], floor_ms[j],
             shape_ms[j] - floor_ms[j] * shape_n[j]);
    qsort(kk, (size_t)nk, sizeof *kk, sp_by_over);
    for (int j = 0; j < nk && j < 40; j++)
        SVLOG("gpu prof split:  %c %016llx/%016llx x%u (%llu %s): %.3f ms, %.3f above the floor (%.1f %%)", kk[j].k, (unsigned long long)kk[j].key, (unsigned long long)kk[j].pkey,
             kk[j].n, (unsigned long long)kk[j].work, kk[j].k == 'v' ? "vertices" : "workgroups", kk[j].ms, kk[j].over, over > 0 ? 100 * kk[j].over / over : 0);
    // by pixel key alone
    static sp_key pk[NSK]; int np = 0;
    for (int j = 0; j < nk; j++) { int i = 0; while (i < np && pk[i].pkey != kk[j].pkey) i++;
        if (i == np) pk[np++] = (sp_key){'p', 0, kk[j].pkey, 0, 0, 0, 0};
        pk[i].n += kk[j].n; pk[i].ms += kk[j].ms; pk[i].over += kk[j].over; }
    qsort(pk, (size_t)np, sizeof *pk, sp_by_over);
    char line[1400]; size_t ln = 0; line[0] = 0;
    for (int j = 0; j < np && j < 24 && ln < sizeof line; j++) ln += (size_t)snprintf(line + ln, sizeof line - ln, " %016llx x%u %.2f/%.2fms;", (unsigned long long)pk[j].pkey, pk[j].n, pk[j].over, pk[j].ms);
    SVLOG("gpu prof split: by pixel shader (above the floor / all):%s", line);
    for (int j = 0; j < np; j++) vka_acct_key_ms('p', pk[j].pkey, pk[j].ms, pk[j].over);   // PEANUTS(plus): DM_VK_ACCT: each pixel shader's time in this split frame
    vka_acct_split_frame();
    vka_acct_frag_frame();
#undef SVLOG
}
#endif
