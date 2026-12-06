// The occlusion queries (vka_oq_*, oq_*) follow Swap2-Native's: Copyright (c) 2026 Swap2-Native contributors, MIT (LICENSE).
// The command replay: hle_nvn.c records the game's NVN commands into the game's own command memory (nvn_obj.h records); a submission replays its handles here into one
// Vulkan command buffer (mtl_sub_begin → mtl_exec per handle → mtl_sub_commit), as nvn_mtl.m does into Metal. This milestone covers what a first frame needs: render targets,
// colour / depth-stencil / texture clears, buffer and texture copies, inline updates and fills, barriers, events, counters and fences. Draws and dispatches log once and are skipped
// until the shader side lands. Every transfer op is followed by a full memory barrier: correct, not fast
#if defined(__ANDROID__)
#include "vka.h"
#include "../nvn/nvn_mtl.h"
#include "../nvn/nvn_timestamp.h"
#include "vka_present_rot.h"
#include "vka_depthcopy_spv.h"
#include "vka_mclear_spv.h"   // PEANUTS
#include "vka_t2tpath.h"
#include "vka_qsched.h"
#include "vka_skipwarn.h"
#include "vka_chunk.h"
#include "vka_lanes.h"
#include "vka_warmnote.h"   // PEANUTS
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t serial; p_set_rt rt; int has_rt; p_scissor sc; int has_sc; int64_t copy_stride, copy_img_stride; int rc_skip; uint64_t rc_pred; int rc_inv; vka_dstate d; } qstate;   // what a queue keeps between submissions (d: the draw state, vka_draw.c)
static qstate S;
enum { NQS = 8 };
static qstate g_qs[NQS]; static int g_nqs;
enum { NSLOT = 8 };
enum { NCHUNK = 64 };   // (32 before 2026-11-17, when parts were cut by draws only: vka_chunk.h)
static struct { VkCommandBuffer cb; uint64_t fence; VkCommandBuffer x[NCHUNK]; int8_t xl[NCHUNK]; VkFence vf; int vf_on; } g_slot[NSLOT];   // xl: the encoder lane whose pool x[i] came from   // vf: set when its commit had no timeline signal (vf_on)   // x: the command buffers a submission goes on in once it hands its first part to the queue (chunk)
static unsigned g_slot_i;
static int g_chunk_draws = -1, g_chunk_us = -1, g_chunk_us_first = -1, g_nx; static uint64_t g_chunk_d0, g_chunk_t0;   // chunk(): draws a part, recording time a part (us), parts this submission, draws and now_ns at its part's start
static uint64_t g_n_cut[VKC_N];   // parts ended, by why (vka_chunk.h; the pace line)
static VkCommandPool g_pool;
// DM_VK_SLOT_POOL=1 (restart; default 0): each command buffer slot has a pool of its own for its first command buffer and its parts', reset as a whole once the slot's last
// submission is done (vkResetCommandPool at the submission's start) instead of each command buffer reset on its own (vkResetCommandBuffer at the start and at every part's
// begin, on the encoder thread). Qualcomm's driver v863.1 spent 3.0 ms a frame of the encoder thread's 14.1 on the parts' end, reset and begin (22 calls a frame, Breath
// of the Wild handheld at 0.75 scale, 2026-11-17), and the encoder thread was the recording's last 3.2 ms (the commit's "encoder drain"). On the phone it made that frame
// later (its GPU start 4.2 ms after the recording's start instead of 2.6, span 19.9 ms instead of 18.7): default 0, one pool with each buffer reset (cause not known)
static VkCommandPool g_spool[NSLOT]; static int g_spm = -1; static PFN_vkResetCommandPool g_rcp;
// The command pool of encoder lane l (DM_VK_RECORD_THREADS, vka_enc.c): lane 0 records from g_pool, each other lane from a pool of its own (a pool's buffers may not be
// recorded on two threads at once). Made on the replay thread before the lane first records from it
static VkCommandPool g_lpool[8];
static VkCommandPool lane_pool(int l) {
    if (l <= 0) return g_pool;
    if (l >= 8) return VK_NULL_HANDLE;
    if (!g_lpool[l]) { VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
                       if (vk.vkCreateCommandPool(V.dev, &pi, NULL, &g_lpool[l])) { g_lpool[l] = VK_NULL_HANDLE; VRED_ONCE("command pool of encoder lane %d not made: its parts are not cut", l); } }
    return g_lpool[l];
}
static vkl_order g_ord;   // (part_submit, below; vka_lanes.h)
static uint32_t g_parts_cut;   // parts of the submission being recorded handed to part_submit (their turns, g_ord)
static VkCommandBuffer g_cb;   // the submission being recorded (NULL without a device)
VkCommandBuffer vka_rp_cb(void) { return g_cb; }
typedef struct { int kind; uint32_t mode, v, type; uint64_t addr, q0, q1; } pop;   // kind 1 event, 2 counter report, 3 frame span, 4 report marker (DM_VK_RC_LOG), 5 counted samples-passed report, 6 occlusion queries given back unread (q0..q1: their sequence numbers), 7 a samples-passed report given its address's last count (DM_VK_OQ_REUSE)
static pop *g_post; static int g_npost, g_postcap;
static uint64_t g_frame, g_stat_ops, g_stat_draws, g_stat_skipped;
static int g_origin_ll = 1, g_queue_origin_ll = 1, g_depth_zero;
_Atomic int vka_synclog_n;   // DM_VK_SYNCLOG: lines left (mtl_wait)
#define g_synclog vka_synclog_n
static double ms_now(void) { return (now_ns() % 1000000000000ull) / 1e6; }
// Render conditions under render_cond (OP_RENDER_COND, rc_known), evaluated on the CPU at record time from the records in memory. A report reaches memory only when its
// submission completes (post_run), so the replay keeps, per report address, the latest report recorded there: its kind and the number of the submission that recorded it
// (open addressing, a power of two, grown at half full; one entry per address, so its size follows the game's distinct report addresses, not its reports). While that
// submission is being recorded or still on the GPU (rc_sub_done), a timestamp report's counter reads 0 (the time goes in the second field: Tears of the Kingdom's
// conditional clears) and a counted samples-passed report (Occlusion queries, below) is unknown; once it is done, memory holds the answer. A report the replay writes as a
// constant (another counter, or samples passed not counted: DM_VK_OCCLUSION=0, no query pool, no reset before it) is unknown for as long as it is the latest at its address.
// An unknown condition keeps drawing: right for occlusion culling, which only saves work. Before 2026-11-08 only the timestamp reports of the submission being recorded
// read 0 (an earlier submission's still on the GPU read old memory) and every address a non-timestamp report had ever written read unknown for good; before that a pair of
// samples-passed reports both read the constant 1 and a RENDER_IF_NOT_EQUAL block on an occlusion query was skipped, and a table of 64 timestamp reports dropped the rest
// (nvn_mtl.m: Splatoon Raiders' 285 ink queries came before its conditional clears, and the clears wiped the lit scene)
enum { RCK_TS = 1, RCK_CONST = 2, RCK_OQ = 3 };   // a timestamp report; a counter written as a constant; a counted samples-passed report
typedef struct { uint64_t addr, sub; uint32_t kind; } rc_ent;
enum { RCM_MAX = 1u << 20 };   // addresses kept at most (24 MB): a condition on a report at an address past it reads memory
static rc_ent *g_rcm; static uint32_t g_rcm_cap, g_rcm_n;
static uint64_t g_n_sub;   // (the submission count, below)
static int g_rc_rec;       // a submission (number g_n_sub) is being recorded: mtl_sub_begin to its commit
static struct { uint64_t sub, fence; } g_rc_subf[64];   // the fences of the latest submissions by number (sub_commit)
static rc_ent *rcm_find(uint64_t a) {
    if (!g_rcm_cap || !a) return NULL;
    for (uint32_t i = (uint32_t)(a >> 4) & (g_rcm_cap - 1);; i = (i + 1) & (g_rcm_cap - 1)) { if (g_rcm[i].addr == a) return &g_rcm[i]; if (!g_rcm[i].addr) return NULL; }
}
static void rc_note(uint64_t a, uint32_t kind) {   // a report recorded at a
    if (!a) return;
    rc_ent *e = rcm_find(a);
    if (!e) {
        if ((g_rcm_n + 1) * 2 > g_rcm_cap) {
            uint32_t nc = g_rcm_cap ? g_rcm_cap * 2 : 4096; rc_ent *t = nc <= 2 * RCM_MAX ? calloc(nc, sizeof *t) : NULL;
            if (!t) { VRED_ONCE("render conditions: the report table cannot grow past %u addresses: conditions on reports at new addresses read memory", g_rcm_n); return; }
            for (uint32_t k = 0; k < g_rcm_cap; k++) if (g_rcm[k].addr) { uint32_t i = (uint32_t)(g_rcm[k].addr >> 4) & (nc - 1); while (t[i].addr) i = (i + 1) & (nc - 1); t[i] = g_rcm[k]; }
            free(g_rcm); g_rcm = t; g_rcm_cap = nc;
        }
        uint32_t i = (uint32_t)(a >> 4) & (g_rcm_cap - 1); while (g_rcm[i].addr) i = (i + 1) & (g_rcm_cap - 1);
        e = &g_rcm[i]; e->addr = a; g_rcm_n++;
    }
    e->sub = g_n_sub; e->kind = kind;
}
static int rc_sub_done(uint64_t s) {   // submission s has completed (its reports are in memory)
    if (g_rc_rec && s == g_n_sub) return 0;
    unsigned k = s % 64;
    if (g_rc_subf[k].sub == s) return g_rc_subf[k].fence <= vka_done();
    return 1;   // 64 or more submissions old: done (mtl_sub_begin waits for a slot's fence before reusing it, and there are NSLOT)
}
static int g_rcl = -1; static _Atomic uint64_t g_rc_done;   // DM_VK_RC_LOG lines left (rcl_op); the latest submission whose reports post_run has written

int vka_origin_ll(void) { return __atomic_load_n(&g_origin_ll, __ATOMIC_RELAXED); }
int vka_queue_origin_ll(void) { return g_queue_origin_ll; }
int vka_depth_zero(void) { return g_depth_zero; }
void mtl_set_origin_lower_left(int on) { if (__atomic_exchange_n(&g_origin_ll, on != 0, __ATOMIC_RELAXED) != (on != 0)) VLOG("window origin: %s", on ? "lower left (the present flips the picture)" : "upper left"); }
void vka_rp_set_queue_origin(int on) { g_queue_origin_ll = on != 0; }
// PEANUTS begin: the presented window's origin (hle_nvn.c nvnWindowInitialize), which the present flips by: -1 until a window presents (then the device's origin)
static int g_present_ll = -1;
void mtl_set_present_origin_lower_left(int on) {
    int v = on != 0, was = __atomic_exchange_n(&g_present_ll, v, __ATOMIC_RELAXED);
    if (was != v && v != vka_origin_ll()) VLOG("window origin: the window was initialized under the %s origin and presents by it, the device has %s since", v ? "lower-left" : "upper-left", v ? "upper-left" : "lower-left");
}
int vka_present_origin_ll(void) { int v = __atomic_load_n(&g_present_ll, __ATOMIC_RELAXED); return v < 0 ? vka_origin_ll() : v; }
// PEANUTS end
void mtl_set_depth_zero(int on) { g_depth_zero = on != 0; }
static void oq_stats(char *b, size_t n, double frames);   // (Occlusion queries)
static void oqw_stats(char *b, size_t n, double frames);   // PEANUTS(plus): DM_VK_OQ_READ
// Replay statistics every 300 frames (DM_VK_STATS=0: none): what a frame costs the GPU in passes and barriers (each pass loads and stores its attachments on a tiler), and the
// CPU per draw (recording: mtl_sub_begin to vkEndCommandBuffer)
extern uint64_t vka_n_rp, vka_n_bar, vka_n_sbar; static uint64_t g_n_ub, g_n_sub, g_rec_ns, g_n_pclear, g_n_chunks;   // PEANUTS: vka_n_sbar
static _Atomic uint64_t g_fstart[64], g_fstart_f[64];   // when the replay began recording each frame's first submission (its number mod 64): the adaptive floor's spans
static uint64_t g_job_frame; static int g_job_frame_set;   // the frame of the submission the worker replays (vka_exec_sub_frame)
void vka_exec_sub_frame(uint64_t f) { g_job_frame = f; g_job_frame_set = 1; }
uint64_t vka_frame_start_ns(uint64_t f) { unsigned k = f % 64; return atomic_load(&g_fstart_f[k]) == f ? atomic_load(&g_fstart[k]) : 0; }   // now_ns; 0 = not known (vka_perf.c)
// When the replay handed the last part of each frame's latest submission with draws to the queue, ns after the frame's start (sub_commit): the pace line's recording window
// (recording start to its end, game submissions apart included) and the GPU's tail after it (the frame's span less this). 0 = not known
static _Atomic uint64_t g_frec[64], g_frec_f[64];
uint64_t vka_frame_rec_ns(uint64_t f) { unsigned k = f % 64; return atomic_load(&g_frec_f[k]) == f ? atomic_load(&g_frec[k]) : 0; }
static void frec_note(uint64_t f) {
    unsigned k = f % 64; uint64_t t0 = vka_frame_start_ns(f), t = now_ns(); if (!t0 || t < t0) return;
    if (atomic_load(&g_frec_f[k]) != f) { atomic_store(&g_frec[k], 0); atomic_store(&g_frec_f[k], f); }
    if (t - t0 > atomic_load(&g_frec[k])) atomic_store(&g_frec[k], t - t0);
}
// The skipped-work warning (vka_skipwarn.h, DM_VK_SKIP_WARN): once per run, when the replay skipped over the threshold's share of the draws and dispatches in two windows of
// VKS_WINDOW frames in a row for causes of the device (refused pipelines and shaders, a missing feature), the [RED] line below and nxhost_skip_status (the launcher's notice)
static vkskip g_skipw; static _Atomic int g_skipw_pct;
extern void vka_draw_skips(uint64_t dev[VKS_N], uint64_t *work, uint64_t *other);
static void skipwarn_frame(uint64_t f) {
    static int th = -1; if (th < 0) th = VKA_ENV("DM_VK_SKIP_WARN", VKS_DEFAULT_PCT);
    if (th <= 0 || g_skipw.fired) return;
    uint64_t dev[VKS_N], work, other; vka_draw_skips(dev, &work, &other);
    if (!vkskip_step(&g_skipw, f, work, dev, other, th)) return;
    int mesh = !strncmp(g_skipw.causes, vks_name[VKS_MESH], strlen(vks_name[VKS_MESH]));   // (the largest cause: this device has no mesh shading, which no driver choice here changes)
    VRED("%d %% of draws skipped over the last %d frames (causes: %s): %s", g_skipw.pct, VKS_WINDOW, g_skipw.causes,
         mesh ? "this GPU has no mesh shading, so some models are missing" : "the GPU driver may not suit this game");
    atomic_store_explicit(&g_skipw_pct, g_skipw.pct, memory_order_release);
}
// The launcher's notice (Native.skipStatus): "<percent> <causes>" once the warning fired, "" before; the buffer ends with a NUL
__attribute__((visibility("default"))) void nxhost_skip_status(char *buf, size_t n) {
    int p = atomic_load_explicit(&g_skipw_pct, memory_order_acquire);
    if (n) { if (p > 0) snprintf(buf, n, "%d %s", p, g_skipw.causes); else buf[0] = 0; }
}
// PEANUTS begin: the "Preparing graphics" notice (vka_warmnote.h): nxhost_warm_status is the pipelines still waiting while draws are skipped for them, 0 = no notice
extern uint64_t vka_draw_warm_skips(void);
static vkwarm g_warm; static _Atomic int g_warm_n;
static void warm_frame(uint64_t f) {
    int on = vkwarm_step(&g_warm, f, vka_draw_warm_skips(), vka_pso_waiting());
    atomic_store_explicit(&g_warm_n, on ? g_warm.waiting : 0, memory_order_release);
}
__attribute__((visibility("default"))) int nxhost_warm_status(void) { return atomic_load_explicit(&g_warm_n, memory_order_acquire); }
// PEANUTS end
void mtl_set_frame(uint64_t f) {
    g_frame = f; vka_ctl_frame(f);
    { if (atomic_load_explicit(&vka_synclog_n, memory_order_relaxed) > 0) VLOG("sync frame %llu begins at %.2f ms", (unsigned long long)f, (now_ns() % 1000000000000ull) / 1e6); }
    skipwarn_frame(f);
    warm_frame(f);   // PEANUTS
    static uint64_t f0, d0, rp0, b0, sb0, ub0, s0, r0, o0, pc0, ch0;   // PEANUTS: sb0
    int on = VKA_ENV("DM_VK_STATS", 1) != 0;
    if (on && f - f0 >= 300) {
        double n = (double)(f - f0);
        if (f0) VLOG("replay up to frame %llu: per frame %.0f draws, %.0f render passes, %.0f clears / copies (%.0f in a pass), %.0f barriers (%.0f full, %.0f scoped), %.0f inline uniform updates, %.1f submissions (%.1f parts); recording %.2f ms a frame (%.2f us a draw)",   // PEANUTS: report both full and scoped barriers
                     (unsigned long long)f, (g_stat_draws - d0) / n, (vka_n_rp - rp0) / n, (g_stat_ops - o0) / n, (g_n_pclear - pc0) / n, (vka_n_bar + vka_n_sbar - b0 - sb0) / n, (vka_n_bar - b0) / n, (vka_n_sbar - sb0) / n, (g_n_ub - ub0) / n, (g_n_sub - s0) / n, (g_n_sub - s0 + g_n_chunks - ch0) / n, (g_rec_ns - r0) / n / 1e6,
                     g_stat_draws > d0 ? (g_rec_ns - r0) / 1e3 / (double)(g_stat_draws - d0) : 0.0);
        { char pb[1500]; void vka_draw_prof(char *b, size_t n, double draws); vka_draw_prof(pb, sizeof pb, (double)(g_stat_draws - d0)); if (pb[0]) VLOG("draw path per draw (us): %s", pb);
          vka_enc_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb);
          vka_floor_stats(pb, sizeof pb); if (pb[0]) VLOG("%s", pb);
          vka_rp_bar_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb);
          vka_rp_disc_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb);   // PEANUTS: NVN discards (vka_rp_discard)
          vka_gbar_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb);
          oq_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb);
          pb[0] = 0; oqw_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb);   // PEANUTS(plus): DM_VK_OQ_READ
          {   // PEANUTS(plus): guest reads through the kernel (vka_draw.c vka_kread)
              extern _Atomic uint64_t vka_kread[3][2]; static uint64_t kr0[3][2]; uint64_t kr[3][2];
              for (int i = 0; i < 3; i++) for (int j = 0; j < 2; j++) kr[i][j] = atomic_load_explicit(&vka_kread[i][j], memory_order_relaxed);
              if (kr[0][0] + kr[1][0] + kr[2][0] > kr0[0][0] + kr0[1][0] + kr0[2][0])
              { extern _Atomic uint64_t vka_krc_hit, vka_krc_miss; static uint64_t h0, m0; uint64_t h = atomic_load(&vka_krc_hit), m = atomic_load(&vka_krc_miss);
                  VLOG("guest reads outside placed memory a frame: texture handles %.1f (%.0f B), uniform words %.1f (%.0f B), shader code %.1f (%.0f B); handle reads from memory %.1f, through the kernel %.1f (DM_VK_KREAD_CACHE)",
                       (kr[0][0] - kr0[0][0]) / n, (kr[0][1] - kr0[0][1]) / n, (kr[1][0] - kr0[1][0]) / n, (kr[1][1] - kr0[1][1]) / n, (kr[2][0] - kr0[2][0]) / n, (kr[2][1] - kr0[2][1]) / n, (h - h0) / n, (m - m0) / n);
                  h0 = h; m0 = m; }
              memcpy(kr0, kr, sizeof kr);
          }
          { char rb[1400]; vka_rs_stats(rb, sizeof rb, n); if (rb[0]) VLOG("%s", rb); }   // PEANUTS: DM_RES_SCALE (vka_resscale.inc)
          { void vka_drv_memo_stats(char *b, size_t n); vka_drv_memo_stats(pb, sizeof pb); if (pb[0]) VLOG("%s", pb); }
          { void vka_tpl_stats(char *b, size_t n); vka_tpl_stats(pb, sizeof pb); if (pb[0]) VLOG("%s", pb); }
          vka_memu_stats(pb, sizeof pb); if (pb[0]) VLOG("%s", pb);
          { void vka_memu_stop_stats(char *b, size_t n, double frames); vka_memu_stop_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb); }
          { void vka_tbuf_stats(char *b, size_t n, double frames); vka_tbuf_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb); }   // PEANUTS: texel buffer views and copies (vka_draw.c)
          { void vka_draw_unplaced(char *b, size_t n); vka_draw_unplaced(pb, sizeof pb); if (pb[0]) VRED("%s", pb); } }   // PEANUTS: draws and buffers lost to memory that is not placed, while the counts move (vka_draw.c)
        { static uint64_t fc; if (f - fc >= 1800) { vka_disp_census(f); fc = f; } }   // (every 1,800 frames)
        vka_dobj_census(f);   // DM_VK_DISP_OBJ (its own interval)
        f0 = f; d0 = g_stat_draws; rp0 = vka_n_rp; b0 = vka_n_bar; sb0 = vka_n_sbar; ub0 = g_n_ub; s0 = g_n_sub; r0 = g_rec_ns; o0 = g_stat_ops; pc0 = g_n_pclear; ch0 = g_n_chunks;   // PEANUTS: sb0
    }
}
uint64_t vka_frame(void) { return g_frame; }
void vka_exec_counts(uint64_t *ops, uint64_t *subs, uint64_t *rec_ns) { *ops = g_stat_ops; *subs = g_n_sub; *rec_ns = g_rec_ns; }
void mtl_stats(uint64_t *passes, uint64_t *draws) { if (passes) *passes = g_stat_ops; if (draws) *draws = g_stat_draws; }
void mtl_prepare(void) { vka_init(); }
void mtl_sub_index(const uint64_t *h, int n) { (void)h; (void)n; }
void mtl_exec_rest(const uint64_t *handles, int n) { (void)handles; (void)n; }

void vka_rp_queue_activate(uint64_t serial) {
    if (S.serial == serial) return;
    int i = 0; while (i < g_nqs && g_qs[i].serial != S.serial) i++;
    if (S.serial) { if (i == g_nqs && g_nqs < NQS) g_nqs++; if (i < NQS) g_qs[i] = S; }
    for (i = 0; i < g_nqs; i++) if (g_qs[i].serial == serial) { S = g_qs[i]; return; }
    memset(&S, 0, sizeof S); S.serial = serial;
}
void vka_rp_queue_forget(uint64_t serial) {
    for (int i = 0; i < g_nqs; i++) if (g_qs[i].serial == serial) { g_qs[i] = g_qs[--g_nqs]; break; }
    if (S.serial == serial) memset(&S, 0, sizeof S);
}
// A finalized program leaves the bindings of every queue (upstream nxnative 1440a736, there for Metal): NVN reads a program only when it is bound, so a game may finalize one that a
// queue still has bound and reuse its memory. Fire Emblem Fortune's Weave does this when its title screen hands over to the opening demo; a binding left in place made the next draw
// read the program's stages from the reused memory. In submission order (the replay worker's job queue), so lists submitted before the finalize still draw with it
static int prog_unbind(vka_dstate *d, const prog_t *p) {
    int n = 0;
    if (d->cprog == p) d->cprog = NULL, n++;
    for (int st = 0; st < VKA_NSTAGE; st++) if (d->bst[st] == p) d->bst[st] = NULL, n++;
    if (n) d->bind_gen++;
    return n;
}
void vka_rp_prog_forget(const prog_t *p) {
    int active = prog_unbind(&S.d, p) > 0, inactive = 0;
    for (int i = 0; i < g_nqs; i++) if (g_qs[i].serial != S.serial && prog_unbind(&g_qs[i].d, p)) inactive++;
    if (active || inactive) { static unsigned n; if (!n++ || !(n & (n - 1))) VLOG("finalized program %p dropped from queue bindings (active queue %d, inactive queues %d; %u times so far)", (const void *)p, active, inactive, n); }
}

static void post(pop o) {
    if (g_npost == g_postcap) { g_postcap = g_postcap ? g_postcap * 2 : 64; g_post = realloc(g_post, (size_t)g_postcap * sizeof *g_post); }
    g_post[g_npost++] = o;
}

// ---------- Occlusion queries (NVN_COUNTER_TYPE_SAMPLES_PASSED) ----------
// NVN's samples-passed counter is cumulative: ResetCounter(SAMPLES_PASSED) zeroes it, every draw after it adds the samples that pass the depth and stencil tests, and
// ReportCounter(SAMPLES_PASSED) writes the count at that point ({count, ticks}) once the GPU gets there; two reports with no reset between keep counting (the second holds the
// first's samples too). Clears add nothing. nvn_mtl.m counts them through visibility result buffers. On Vulkan a query cannot outlive its render pass, so after a reset the
// first draw of a pass begins an occlusion query (PRECISE when the device has occlusionQueryPrecise, which vka_dev.c enables with its other features), recorded through the
// encoder in order with the draws; it ends at the pass end (vka_rp_end), before a clear inside the pass, at a report and at a reset. The queries since the last report (or
// reset) are the next report's segment, handed to the completion thread with that report's fence: post_run adds their results to the running count (from 0 after a reset),
// writes it into guest memory with the completion time, and gives the queries back to the ring (vkResetQueryPool: hostQueryReset, a Vulkan 1.2 feature vka_dev.c enables).
// Nothing waits for the GPU: a result not available after its fence counts 1 sample, and so does a draw made while counting that got no query (the ring was full) or that
// the replay skipped (no pipeline, no shader, DrawTexture, a GPU hang): what is not known reads as visible. A draw skipped by a render condition counts nothing, as on the
// GPU. The queries are a ring of OQ_N by sequence number: the replay thread takes them in order and the completion thread gives them back in the same order. One count serves
// every queue, as on Metal. Until 2026-11-08 every samples-passed report wrote a constant 1; DM_VK_OCCLUSION=0 (read once, at the first samples-passed reset or report)
// still does, as does a report before any samples-passed reset (its count is not defined). After Swap2-Native's design and code (vka_oq_*, compile-checked there only; see the file header).
// Costs: a query pool of OQ_N (a few hundred KB of driver memory), 16 more bytes per posted report, one vkGetQueryPoolResults per counted report on the completion thread.
// The replay statistics (DM_VK_STATS) print "occlusion queries per frame: ..."
enum { OQ_N = 16384, OQ_RB = 256 };   // queries in the ring; results read at a time
static struct { VkQueryPool pool; int precise; PFN_vkResetQueryPool hreset; PFN_vkGetQueryPoolResults get; } OQ;   // PEANUTS: begin and end through vk (the encoder's query opcodes, #263)
static int g_oq = -1;                           // 1 counted; 0 the constant 1 (DM_VK_OCCLUSION=0, no device, no host query reset or no pool); -1 not decided yet
static int g_oq_count, g_oq_fresh, g_oq_open;   // a samples-passed reset came (draws count); a reset since the last report (its count starts from 0); a query is active in the open pass
static uint32_t g_oq_lost;                      // draws of the segment that count 1 sample each (no query, or skipped by the replay)
static uint64_t g_oq_head, g_oq_seg0;           // the next query's sequence number; the segment's first
static _Atomic uint64_t g_oq_ready;             // queries below it are reset and may begin (the completion thread moves it on)
static uint64_t g_oq_acc; static pthread_mutex_t g_oq_mu = PTHREAD_MUTEX_INITIALIZER;   // the running count (post_run; vka_fence_cpu may run a submission's effects on another thread)
static uint64_t g_oqs_reset, g_oqs_rep, g_oqs_const, g_oqs_q, g_oqs_full, g_oqs_skip, g_oqs_fly; static _Atomic uint64_t g_oqs_unav, g_oqs_zero;   // statistics (oq_stats)
// PEANUTS(plus): counting stops at a report until the next reset (Banana Native 5197df06; DM_VK_OQ_STOP, live, default off): a game that resets before each queried
// group of draws and reports after it (Orbitals, Ocarina of Time) never reads what the draws between a report and the next reset add, yet every pass among them began a
// query. While held, the draws are only counted; a report that comes before a reset counts them 1 sample each, as visible, and from then on counting goes on after a report
static int g_oq_held, g_oq_nostop; static uint32_t g_oq_held_draws; static uint64_t g_oqs_held, g_oqs_heldlost;
static int oq_on(void) {
    if (g_oq >= 0) return g_oq;
    g_oq = 0;
    // PEANUTS: DM_VK_NO_OCCLUSION=1 is DM_VK_OCCLUSION=0 for a game option (options give KEY=1 lines); DM_VK_OCCLUSION, when set, wins
    if (!VKA_ENV("DM_VK_OCCLUSION", !VKA_ENV("DM_VK_NO_OCCLUSION", 0))) { VLOG("occlusion queries: off (DM_VK_OCCLUSION=0 or DM_VK_NO_OCCLUSION=1): every samples-passed report writes 1"); return 0; }
    if (!vka_ok()) { VRED("occlusion queries: no device: every samples-passed report writes 1"); return 0; }
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vk.vkGetPhysicalDeviceFeatures2(V.pd, &f2);   // (the device was made with every feature it has: vka_dev.c)
    // PEANUTS: vkCmdBeginQuery and vkCmdEndQuery are the vk table's (vka_enc.c hooks them, #263)
    OQ.hreset = (PFN_vkResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkResetQueryPool"); OQ.get = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    PFN_vkCreateQueryPool create = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
    if (!f12.hostQueryReset || !OQ.hreset) { VRED("occlusion queries: the device has no host query reset: every samples-passed report writes 1"); return 0; }
    OQ.precise = f2.features.occlusionQueryPrecise != 0;
    VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = OQ_N};
    VkResult r = create && vk.vkCmdBeginQuery && vk.vkCmdEndQuery && OQ.get ? create(V.dev, &ci, NULL, &OQ.pool) : VK_ERROR_FEATURE_NOT_PRESENT;   // PEANUTS: (#263)
    if (r) { OQ.pool = VK_NULL_HANDLE; VRED("occlusion queries: no query pool (%d): every samples-passed report writes 1", r); return 0; }
    OQ.hreset(V.dev, OQ.pool, 0, OQ_N); atomic_store(&g_oq_ready, OQ_N);
    VLOG("occlusion queries: counted on the GPU (%s; a ring of %d; DM_VK_OCCLUSION=0: the constant 1)", OQ.precise ? "precise counts" : "not precise: a nonzero count for any sample", OQ_N);
    return g_oq = 1;
}
// PEANUTS(plus) begin: DM_VK_OQ_REUSE=<n> (live; default 0 = every report counted, as before): a report address counted on the GPU once in n of its occurrences; in
// the others its segment's draws begin no query and the report gives the count the address got last (written at the completion, as a counted report). The game
// (Ocarina of Time: ~617 samples-passed reports a frame, 63 % of them 0 samples) then culls by a count up to n - 1 occurrences old, as occlusion culling a frame
// behind does; an object that comes into view can show that much later. Whether a segment is reused is decided at its reset, before its address is known: the
// address the same reset ordinal of the frame before reported (a report at another address, or one never counted, writes 1: visible). The A/B for counted
// queries' cost: Turnip records each query's begin and end with its own events in every bin
enum { OQR_N = 8192, OQR_ORD = 4096, OQR_PROBE = 32 };
static struct { uint64_t addr, value, seen; uint32_t occ; uint8_t have; } g_oqr[OQR_N];   // by report address (open addressing; value under g_oq_mu; seen: the frame it was last asked for)
static uint64_t g_oqr_ord[OQR_ORD], g_oqr_pred, g_oqr_frame; static uint32_t g_oqr_k; static int g_oqr_seg;   // the frame's reset ordinal k; this segment reused (its predicted address)
static uint64_t g_oqrs_reused, g_oqrs_miss, g_oqrs_addr, g_oqrs_paused;
// A reused segment whose report comes at another address than predicted gives that address's own last count when it has one (OoT: plus81 predicted none of 900
// reused reports a frame, each written 1, and the game drew what it would have culled: 2,413 draws and 50 ms of GPU a frame against about 1,100 and 36). When over a
// quarter of the last OQR_WIN reused reports still had no count, reuse pauses for OQR_PAUSE frames (every report counted, as with the table full in plus79), then is tried again
enum { OQR_WIN = 1024, OQR_PAUSE = 900 };
static uint32_t g_oqr_wh, g_oqr_wm; static uint64_t g_oqr_off_until; static int g_oqr_nlog;
// The slot of address a among the OQR_PROBE after its hash: its own, else a free one, else the one asked for longest ago, taken over (its history dropped: the address
// is counted again). plus79 searched the whole table: Ocarina of Time's report addresses move from frame to frame, the 8,192 slots filled within minutes, and every report
// and reset then scanned all of them: 77 % of the replay thread's samples, about 20 of its 27 ms a frame (plus79 standing, DM_VK_PROF_SAMPLE)
static int oqr_slot(uint64_t a) {
    if (!a) return -1;
    size_t i = (size_t)((a * 0x9E3779B97F4A7C15ull) >> 51) & (OQR_N - 1), v = i; uint64_t old = UINT64_MAX;
    for (int k = 0; k < OQR_PROBE; k++, i = (i + 1) & (OQR_N - 1)) {
        if (g_oqr[i].addr == a) { g_oqr[i].seen = g_frame; return (int)i; }
        if (!g_oqr[i].addr) { v = i; break; }
        if (g_oqr[i].seen < old) { old = g_oqr[i].seen; v = i; }
    }
    g_oqr[v].addr = a; g_oqr[v].value = 0; g_oqr[v].occ = 0; g_oqr[v].have = 0; g_oqr[v].seen = g_frame;
    return (int)v;
}
// PEANUTS(plus) end
// PEANUTS(plus) begin: DM_VK_RC_GPU=<n> (live; default 0): render conditions on counted occlusion queries still in flight decided by the GPU, as the console does.
// Ocarina of Time draws each object with a samples-passed query in its depth pass and its colour draw under a render condition on that report (about 490 a frame at
// Kokiri Forest, plus89), in a later submission. The report is not in memory when the condition is recorded, so the replay drew every one of them (rc_known:
// unknown draws), while about half of the reports read 0 samples. With 1: at each submission's commit the results of the queries it began are copied into a buffer
// (one 32-bit word per ring slot), and a vertex draw under a condition whose one side is a counted report of an earlier submission made of one query (the other side
// known: 0) is recorded between vkCmdBeginConditionalRenderingEXT and vkCmdEndConditionalRenderingEXT on that word. Mesh draws, clears and dispatches under such a
// condition still run, as before. 2 (diagnostic, wrong picture): those draws skipped on the CPU, the most the GPU path could save
static struct { int ok; VkBuffer buf; VkDeviceMemory mem; PFN_vkCmdCopyQueryPoolResults copy; PFN_vkCmdBeginConditionalRenderingEXT beg; PFN_vkCmdEndConditionalRenderingEXT end; uint64_t sub_q0, q_from; } RCG;   // q_from: the first query whose result is copied
enum { RCQ_N = 8192 };
static struct { uint64_t addr, sub, q0; uint32_t nq, lost; uint8_t fresh; } g_rcq[RCQ_N];   // the latest counted reports by address (direct-mapped; a collision only loses the GPU path)
static uint64_t g_rcgs_gpu, g_rcgs_cpu, g_rcgs_no, g_rcgs_copies, g_rcgs_cq;
// PEANUTS(plus): DM_VK_OQ_EARLY=1 (live; default 0): a counted samples-passed report (a fresh segment: a reset before it) is written into guest memory as soon as its
// queries are available, by a poller thread (oqe_main, every 0.5 ms while any wait), instead of only after its whole submission's fence and the completion thread's
// turn (post_run, which writes the same count again). On the console the GPU writes the report when it passes it; Ocarina of Time reads its object queries back on
// the CPU a frame or so later to decide what it draws at all, and a report not there yet reads as visible (its draws per frame at one spot went 818-2,420 by run)
enum { OQE_N = 4096 };
static struct { uint64_t addr, q0, q1; uint32_t lost; } g_oqe[OQE_N]; static uint64_t g_oqe_h, g_oqe_t;   // under g_oq_mu
static _Atomic uint64_t g_oqes_early, g_oqes_late; static int g_oqe_th;   // statistics: conditions given to the GPU, skipped on the CPU (=2), left drawing; copies, queries copied
// PEANUTS(plus): DM_VK_OQ_READ=<main offset> (probe.c, at start; OoT 354ae88: its object-query reader's load of a report's count): the game reads its samples-passed
// reports on the CPU two of its frames after it made them, with no wait (main+0x364cb40 asks for its stamp + 2 == the frame counter), trusting the GPU to be done, as
// on the console. A report is written here only after its submission's fence: one not written yet reads what the slot held before (another object's count, frames old).
// Each read is counted by what this table knows of its address (recorded and still in flight, written, never seen) and by the age of the time written with it; with
// DM_VK_OQ_READ_WAIT=<ms> (live; default 0) a read of a report still in flight waits for its completion up to that long, so the game reads what the console's would
enum { OQW_N = 1 << 15 };
static struct { _Atomic uint64_t addr; _Atomic uint32_t rec, done; } g_oqw[OQW_N];   // direct-mapped by report address; rec: reports recorded, done: written
static _Atomic uint64_t g_oqws_n, g_oqws_fly, g_oqws_none, g_oqws_wait, g_oqws_tmo, g_oqws_wns, g_oqws_zero, g_oqws_age[5];
static void oqw_rec(uint64_t a) { unsigned i = (unsigned)(a >> 4) & (OQW_N - 1);
    if (atomic_load_explicit(&g_oqw[i].addr, memory_order_relaxed) != a) { atomic_store(&g_oqw[i].done, 0); atomic_store(&g_oqw[i].rec, 0); atomic_store(&g_oqw[i].addr, a); }
    atomic_fetch_add_explicit(&g_oqw[i].rec, 1, memory_order_release); }
static void oqw_done(uint64_t a) { unsigned i = (unsigned)(a >> 4) & (OQW_N - 1); if (atomic_load_explicit(&g_oqw[i].addr, memory_order_relaxed) == a) atomic_fetch_add_explicit(&g_oqw[i].done, 1, memory_order_release); }
int64_t vka_rc_pred_off = -1; int vka_rc_pred_inv, vka_rc_pred_open;   // vka_draw.c: the next vertex draw is predicated on this word of the buffer (-1: none)
static int rc_known(uint64_t a, uint64_t *v);
static int rcg_mode(void) { return VKA_ENV("DM_VK_RC_GPU", 0); }
static int rcg_init(void) {
    if (RCG.ok) return RCG.ok > 0;
    RCG.ok = -1;
    if (!V.cond_render || !OQ.pool) { VLOG("render conditions on the GPU (DM_VK_RC_GPU): %s", !OQ.pool ? "no counted occlusion queries" : "the device has no VK_EXT_conditional_rendering"); return 0; }
    RCG.copy = (PFN_vkCmdCopyQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkCmdCopyQueryPoolResults");
    RCG.beg = (PFN_vkCmdBeginConditionalRenderingEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdBeginConditionalRenderingEXT");
    RCG.end = (PFN_vkCmdEndConditionalRenderingEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdEndConditionalRenderingEXT");
    if (!RCG.copy || !RCG.beg || !RCG.end) { VRED("render conditions on the GPU: entry points missing"); return 0; }
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)OQ_N * 4, .usage = VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &RCG.buf)) { RCG.buf = VK_NULL_HANDLE; VRED("render conditions on the GPU: no buffer"); return 0; }
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, RCG.buf, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); if (t == UINT32_MAX) t = vka_mem_type(mr.memoryTypeBits, 0, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &RCG.mem) || vk.vkBindBufferMemory(V.dev, RCG.buf, RCG.mem, 0)) { VRED("render conditions on the GPU: no memory"); return 0; }
    RCG.sub_q0 = RCG.q_from = g_oq_head; RCG.ok = 1;
    VLOG("render conditions on the GPU (DM_VK_RC_GPU): conditions on counted queries in flight predicated on their results (%d slots)", OQ_N);
    return 1;
}
typedef struct { VkCommandBuffer cb; VkBuffer buf; VkDeviceSize off; uint32_t inv; } rcg_beg_t;
static void rcg_beg_call(const void *a) { rcg_beg_t b; memcpy(&b, a, sizeof b);
    VkConditionalRenderingBeginInfoEXT ci = {VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT, .buffer = b.buf, .offset = b.off, .flags = b.inv ? VK_CONDITIONAL_RENDERING_INVERTED_BIT_EXT : 0};
    RCG.beg(b.cb, &ci); }
static void rcg_end_call(const void *a) { VkCommandBuffer cb; memcpy(&cb, a, sizeof cb); RCG.end(cb); }
typedef struct { VkCommandBuffer cb; VkQueryPool qp; uint32_t q, n; VkBuffer buf; } rcg_copy_t;
static void rcg_copy_call(const void *a) { rcg_copy_t c; memcpy(&c, a, sizeof c);
    RCG.copy(c.cb, c.qp, c.q, c.n, c.buf, (VkDeviceSize)c.q * 4, 4, VK_QUERY_RESULT_PARTIAL_BIT);   // (ended earlier on this queue: the partial value is the final one)
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT};
    vk.vkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT, 0, 1, &mb, 0, NULL, 0, NULL); }
// vka_draw.c, around a predicated draw (inside its pass), in order with the encoder's calls
void vka_rc_pred_begin(VkCommandBuffer cb) { rcg_beg_t b = {cb, RCG.buf, (VkDeviceSize)vka_rc_pred_off, (uint32_t)vka_rc_pred_inv}; if (!vka_enc_call(rcg_beg_call, &b, sizeof b)) rcg_beg_call(&b); }
void vka_rc_pred_end(VkCommandBuffer cb) { if (!vka_enc_call(rcg_end_call, &cb, sizeof cb)) rcg_end_call(&cb); }
// sub_commit, outside any pass: the results of the queries this submission began, into their slots
static void rcg_commit(void) {
    if (RCG.ok <= 0 || !g_cb) { RCG.sub_q0 = g_oq_head; return; }
    uint64_t q = RCG.sub_q0, e = g_oq_head; RCG.sub_q0 = e;
    if (e - q > OQ_N) q = e - OQ_N;
    while (q < e) { uint32_t s = (uint32_t)(q % OQ_N), k = (uint32_t)(e - q < OQ_N - s ? e - q : OQ_N - s);
        rcg_copy_t c = {g_cb, OQ.pool, s, k, RCG.buf}; if (!vka_enc_call(rcg_copy_call, &c, sizeof c)) rcg_copy_call(&c);
        g_rcgs_copies++; g_rcgs_cq += k; q += k; }
}
// A condition whose sides rc_known could not tell: 1 when one side is a counted report of one query in an earlier submission (its word's offset in *off) and the
// other side known 0; *inv: draw when the count is 0
static int rcg_pred(const p_render_cond *rc, uint64_t *off, int *inv) {
    for (int side = 0; side < 2; side++) {
        uint64_t a = rc->addr + (side ? 16 : 0), o = rc->addr + (side ? 0 : 16), v;
        const rc_ent *e = rcm_find(a); if (!e || e->kind != RCK_OQ || rc_sub_done(e->sub)) continue;
        if (e->sub == g_n_sub && g_rc_rec) continue;   // (this submission's own report: not copied yet)
        unsigned i = (unsigned)(a >> 4) & (RCQ_N - 1);
        if (g_rcq[i].addr != a || g_rcq[i].sub != e->sub || g_rcq[i].nq != 1 || g_rcq[i].lost || !g_rcq[i].fresh || g_rcq[i].q0 < RCG.q_from) continue;
        if (!rc_known(o, &v) || v) continue;
        *off = (g_rcq[i].q0 % OQ_N) * 4; *inv = rc->mode ? 0 : 1;   // not equal: draw when the count is not 0; equal: when it is 0
        return 1;
    }
    return 0;
}
// Before (on 1) and after (0) a draw under a condition rcg_pred gave to the GPU: vka_draw.c predicates it; no instanced run takes it in or goes on from it
static void rcg_draw(int on) {
    if (!S.rc_pred) return;
    vka_draw_run_break();
    if (on) { vka_rc_pred_off = (int64_t)(S.rc_pred - 1); vka_rc_pred_inv = S.rc_inv; return; }
    vka_rc_pred_off = -1;
    if (vka_rc_pred_open) { vka_rc_pred_end(g_cb); vka_rc_pred_open = 0; }   // (vka_draw returned before its draw: a skip)
}
// PEANUTS(plus) end
static void oq_rec(uint32_t q, uint32_t end) {   // PEANUTS: in order with the encoder's calls: its query opcodes (#263)
    if (end) vk.vkCmdEndQuery(g_cb, OQ.pool, q);
    else vk.vkCmdBeginQuery(g_cb, OQ.pool, q, OQ.precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
}
static void oq_close(void) { if (g_oq_open) { g_oq_open = 0; oq_rec((uint32_t)((g_oq_head - 1) % OQ_N), 1); vka_draw_run_break(); } }   // (an instanced run is not extended past the query)
void vka_oq_pass_end(void) { oq_close(); }   // vka_draw.c: the pass ends, or a clear is recorded inside it
void vka_oq_draw(void) {   // vka_draw.c: a draw about to be recorded in the open pass; while counting, the pass's first draw (or the first after a report or a clear) begins a query
    if (!g_oq_count || g_oq_open || !g_cb || g_oqr_seg) return;   // PEANUTS(plus): (a reused segment: DM_VK_OQ_REUSE)
    if (g_oq_held) { g_oq_held_draws++; g_oqs_held++; return; }   // PEANUTS(plus): DM_VK_OQ_STOP: counting stopped at a report, no query until the next reset
    uint64_t ready = atomic_load_explicit(&g_oq_ready, memory_order_acquire);
    if (g_oq_head >= ready) { g_oq_lost++; g_oqs_full++; return; }   // the ring is full: this draw counts 1
    if (g_oq_head + 1 - (ready - OQ_N) > g_oqs_fly) g_oqs_fly = g_oq_head + 1 - (ready - OQ_N);
    oq_rec((uint32_t)(g_oq_head % OQ_N), 0); g_oq_head++; g_oq_open = 1; g_oqs_q++; vka_gp_count('q');   // PEANUTS: DM_VK_GPUPROF
}
static void oq_reset(void) {   // OP_RESET_COUNTER(SAMPLES_PASSED)
    g_oqs_reset++;
    if (!oq_on()) return;
    // PEANUTS: DM_VK_OCCLUSION=0 set live (an A/B phase, DM_VK_AB): no new segment is counted, the open one gives its queries back; the reports write 1 again until it is 1
    if (!VKA_ENV("DM_VK_OCCLUSION", !VKA_ENV("DM_VK_NO_OCCLUSION", 0))) {
        if (g_oq_count) { oq_close(); vka_draw_run_break(); if (g_oq_head > g_oq_seg0 && g_cb) post((pop){6, 0, 0, 0, 0, g_oq_seg0, g_oq_head}); g_oq_seg0 = g_oq_head; g_oq_count = 0; g_oq_lost = 0; }
        return;
    }
    oq_close(); vka_draw_run_break();
    if (g_oq_head > g_oq_seg0 && g_cb) post((pop){6, 0, 0, 0, 0, g_oq_seg0, g_oq_head});   // the queries since the last report: no report reads them (after a hang they are not given back)
    g_oq_seg0 = g_oq_head; g_oq_count = 1; g_oq_fresh = 1; g_oq_lost = 0; g_oq_held = 0; g_oq_held_draws = 0;
    // PEANUTS(plus): DM_VK_OQ_REUSE: this segment reused when the address its ordinal reported last frame has a count and is not due to be counted
    { int n = VKA_ENV("DM_VK_OQ_REUSE", 0); g_oqr_seg = 0; g_oqr_pred = 0;
      if (g_oqr_frame != g_frame) { g_oqr_frame = g_frame; g_oqr_k = 0; if (n >= 2 && g_frame < g_oqr_off_until) g_oqrs_paused++; }
      uint32_t k = g_oqr_k++;
      if (n >= 2 && k < OQR_ORD && g_oqr_ord[k] && g_frame >= g_oqr_off_until) {
          pthread_mutex_lock(&g_oq_mu); int s = oqr_slot(g_oqr_ord[k]);
          if (s >= 0 && g_oqr[s].have && g_oqr[s].occ % (uint32_t)n) { g_oqr_seg = 1; g_oqr_pred = g_oqr_ord[k]; }
          pthread_mutex_unlock(&g_oq_mu);
      } }
}
static int oq_report(uint64_t ad, uint32_t t) {   // OP_REPORT_COUNTER(SAMPLES_PASSED): 1 = counted (its segment goes to the completion thread), 0 = the constant 1
    g_oqs_rep++;
    if (!oq_on() || !g_oq_count) { g_oqs_const++; return 0; }
    // No command buffer (a GPU hang: its effects run at once on the CPU, vka_fence_cpu): the constant 1, not an empty segment's 0; the segment stays open for the next counted report
    if (!g_cb) { g_oqs_const++; return 0; }
    if (g_oq_held) {   // PEANUTS(plus): DM_VK_OQ_STOP: a report with no reset since the last one: the draws between were not counted, 1 sample each, and it no longer stops
        g_oq_lost += g_oq_held_draws; g_oqs_heldlost += g_oq_held_draws;
        if (!g_oq_nostop) { g_oq_nostop = 1; VLOG("occlusion queries: a samples-passed report came after another with no reset between: the %u draws since counted 1 sample each; "
                                                  "from now on counting goes on after a report (as with DM_VK_OQ_STOP=0)", g_oq_held_draws); }
        g_oq_held = 0; g_oq_held_draws = 0;
    }
    // On Qualcomm 891.14, closing the depth pass after a counted query keeps Ocarina of Time's cave geometry stable.
    // Store and reload the attachments through vka_rp_end. The reported count and its completion fence still use the regular query path.
    int split = g_oq_open && vka_rp_depth(NULL, NULL) &&
                VKA_ENV("DM_VK_OQ_SPLIT_PASS", DM_GAME_OCCLUSION_SPLIT_PASS && V.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY);
    oq_close(); vka_draw_run_break();   // (draws after it begin a new query; an instanced run is not extended across the report, even with no query open)
    // PEANUTS(plus): DM_VK_OQ_REUSE: the ordinal's address noted, its occurrences counted; a reused segment's report gives the address's last count (a mispredicted one 1)
    { uint32_t k = g_oqr_k ? g_oqr_k - 1 : 0; if (g_oqr_frame == g_frame && k < OQR_ORD) g_oqr_ord[k] = ad;
      pthread_mutex_lock(&g_oq_mu); int s = oqr_slot(ad); if (s >= 0) g_oqr[s].occ++; pthread_mutex_unlock(&g_oq_mu);
      if (g_oqr_seg) {
          g_oqr_seg = 0;
          if (ad == g_oqr_pred && s >= 0) { post((pop){7, 0, 0, t, ad, (uint64_t)s, 0}); g_oqrs_reused++; g_oqr_wh++; }
          else if (s >= 0 && g_oqr[s].have) { post((pop){7, 0, 0, t, ad, (uint64_t)s, 0}); g_oqrs_addr++; g_oqr_wh++; }   // (another address, counted before: its own last count)
          else { post((pop){2, 0, 0, t, ad, 0}); g_oqrs_miss++; g_oqr_wm++; }   // (the constant 1: visible)
          if (g_oqr_wh + g_oqr_wm >= OQR_WIN) {
              if (4 * g_oqr_wm > g_oqr_wh + g_oqr_wm) { g_oqr_off_until = g_frame + OQR_PAUSE;
                  if (g_oqr_nlog++ < 8) VLOG("occlusion query reuse paused for %d frames at frame %llu: %u of the last %u reused reports had no count of their address (DM_VK_OQ_REUSE)", OQR_PAUSE, (unsigned long long)g_frame, g_oqr_wm, g_oqr_wh + g_oqr_wm); }
              g_oqr_wh = g_oqr_wm = 0;
          }
          g_oq_seg0 = g_oq_head; g_oq_fresh = 0; g_oq_lost = 0;
          if (split) vka_rp_end();
          return 1;
      } }
    post((pop){5, (uint32_t)g_oq_fresh, g_oq_lost, t, ad, g_oq_seg0, g_oq_head});
    oqw_rec(ad);   // PEANUTS(plus): DM_VK_OQ_READ (above)
    if (g_oq_fresh && g_oq_head > g_oq_seg0 && VKA_ENV("DM_VK_OQ_EARLY", 0)) {   // PEANUTS(plus): DM_VK_OQ_EARLY (above)
        void oqe_start(void); oqe_start();
        pthread_mutex_lock(&g_oq_mu);
        if (g_oqe_h - g_oqe_t < OQE_N) { unsigned k = (unsigned)(g_oqe_h++ % OQE_N); g_oqe[k].addr = ad; g_oqe[k].q0 = g_oq_seg0; g_oqe[k].q1 = g_oq_head; g_oqe[k].lost = g_oq_lost; }
        pthread_mutex_unlock(&g_oq_mu);
    }
    { unsigned i = (unsigned)(ad >> 4) & (RCQ_N - 1);   // PEANUTS(plus): DM_VK_RC_GPU (above)
      g_rcq[i].addr = ad; g_rcq[i].sub = g_n_sub; g_rcq[i].q0 = g_oq_seg0; g_rcq[i].nq = (uint32_t)(g_oq_head - g_oq_seg0); g_rcq[i].lost = g_oq_lost; g_rcq[i].fresh = (uint8_t)g_oq_fresh; }
    g_oq_seg0 = g_oq_head; g_oq_fresh = 0; g_oq_lost = 0;
    if (!g_oq_nostop && VKA_ENV("DM_VK_OQ_STOP", 0)) g_oq_held = 1;   // PEANUTS(plus): until the next reset (or a report before it)
    if (split) vka_rp_end();
    return 1;
}
static void oq_lost(uint64_t skipped0) {   // after a draw while counting: one the replay skipped counts 1
    if (!g_oq_count) return;
    uint64_t sk = 0; vka_draw_stats(NULL, &sk, NULL, NULL);
    if (sk > skipped0) { g_oq_lost++; g_oqs_skip++; }
}
static void oq_done(const pop *o, uint64_t ticks) {   // post_run, after the fence of the submission that recorded o
    pthread_mutex_lock(&g_oq_mu);
    if (o->kind == 5) {
        uint64_t sum = o->v, r[2 * OQ_RB];   // (the draws that count 1)
        for (uint64_t q = o->q0; q < o->q1;) {
            uint32_t s = (uint32_t)(q % OQ_N), k = (uint32_t)(o->q1 - q < OQ_N - s ? o->q1 - q : OQ_N - s); if (k > OQ_RB) k = OQ_RB;
            memset(r, 0, 16 * (size_t)k);
            VkResult e = OQ.get(V.dev, OQ.pool, s, k, 16 * (size_t)k, r, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);   // (no wait: VK_NOT_READY leaves the unavailable ones 0)
            for (uint32_t i = 0; i < k; i++) if (e < 0 || !r[2 * i + 1]) { sum++; atomic_fetch_add_explicit(&g_oqs_unav, 1, memory_order_relaxed); } else sum += r[2 * i];
            q += k;
        }
        if (o->mode) g_oq_acc = 0;
        g_oq_acc += sum;
        if (!g_oq_acc) atomic_fetch_add_explicit(&g_oqs_zero, 1, memory_order_relaxed);
        uint64_t rec[2] = {g_oq_acc, ticks}; memcpy((void *)(uintptr_t)o->addr, rec, sizeof rec);
        oqw_done(o->addr);   // PEANUTS(plus): DM_VK_OQ_READ
        { int s = oqr_slot(o->addr); if (s >= 0) { g_oqr[s].value = g_oq_acc; g_oqr[s].have = 1; } }   // PEANUTS(plus): DM_VK_OQ_REUSE's last count of the address
    }
    if (o->q1 > o->q0) {   // given back, in order
        for (uint64_t q = o->q0; q < o->q1;) { uint32_t s = (uint32_t)(q % OQ_N), k = (uint32_t)(o->q1 - q < OQ_N - s ? o->q1 - q : OQ_N - s); OQ.hreset(V.dev, OQ.pool, s, k); q += k; }
        atomic_store_explicit(&g_oq_ready, o->q1 + OQ_N, memory_order_release);
    }
    pthread_mutex_unlock(&g_oq_mu);
}
static void oq_stats(char *b, size_t n, double frames) {   // every 300 frames with the replay statistics (no line while the game resets and reports none)
    static uint64_t r0, p0, c0, q0, f0, s0, u0, z0, ru0, rm0, ra0, rp0;
    uint64_t un = atomic_load(&g_oqs_unav), ze = atomic_load(&g_oqs_zero);
    b[0] = 0;
    if (frames > 0 && (g_oqs_reset != r0 || g_oqs_rep != p0)) {
        if (g_oq != 1) snprintf(b, n, "occlusion queries per frame (not counted: %s): %.1f samples-passed resets, %.1f reports, each written 1", g_oq < 0 ? "not decided yet" : "DM_VK_OCCLUSION=0 or no query pool",
                                (g_oqs_reset - r0) / frames, (g_oqs_rep - p0) / frames);
        else snprintf(b, n, "occlusion queries per frame (counted, %s): %.1f samples-passed resets, %.1f reports (%.1f written 1: before any reset or without the GPU; %.1f counted read 0 samples), "
                      "%.1f queries begun, %.1f draws counted 1 without a query (%.1f with the ring full, %.1f skipped by the replay), %.1f results not available after their fence (counted 1); "
                      "queries in flight up to %llu of %d; reports given their address's last count %.1f (%.1f at another address than predicted), mispredicted (written 1) %.1f, frames paused %.0f (DM_VK_OQ_REUSE)",
                      OQ.precise ? "precise" : "not precise", (g_oqs_reset - r0) / frames, (g_oqs_rep - p0) / frames, (g_oqs_const - c0) / frames, (ze - z0) / frames, (g_oqs_q - q0) / frames,
                      (g_oqs_full - f0 + g_oqs_skip - s0) / frames, (g_oqs_full - f0) / frames, (g_oqs_skip - s0) / frames, (un - u0) / frames, (unsigned long long)g_oqs_fly, OQ_N, (g_oqrs_reused - ru0 + g_oqrs_addr - ra0) / frames, (g_oqrs_addr - ra0) / frames, (g_oqrs_miss - rm0) / frames, (double)(g_oqrs_paused - rp0));
    }
    {   // PEANUTS(plus): DM_VK_RC_GPU
        static uint64_t g0, k0, n0, y0, yq0; size_t l = strlen(b);
        if (b[0] && frames > 0 && (g_rcgs_gpu != g0 || g_rcgs_cpu != k0 || g_rcgs_no != n0))
            snprintf(b + l, n - l, "; render conditions on queries in flight a frame: %.1f predicated on the GPU, %.1f skipped (DM_VK_RC_GPU=2), %.1f left drawing; %.1f result copies (%.1f queries)",
                     (g_rcgs_gpu - g0) / frames, (g_rcgs_cpu - k0) / frames, (g_rcgs_no - n0) / frames, (g_rcgs_copies - y0) / frames, (g_rcgs_cq - yq0) / frames);
        g0 = g_rcgs_gpu; k0 = g_rcgs_cpu; n0 = g_rcgs_no; y0 = g_rcgs_copies; yq0 = g_rcgs_cq;
        static uint64_t e0, l0; uint64_t ee = atomic_load(&g_oqes_early), el = atomic_load(&g_oqes_late); l = strlen(b);
        if (b[0] && frames > 0 && (ee != e0 || el != l0)) snprintf(b + l, n - l, "; reports written early %.1f, by the completion first %.1f (DM_VK_OQ_EARLY)", (ee - e0) / frames, (el - l0) / frames);
        e0 = ee; l0 = el;
        static uint64_t h0, hl0; l = strlen(b);   // PEANUTS(plus): DM_VK_OQ_STOP
        if (b[0] && frames > 0 && g_oqs_held != h0) snprintf(b + l, n - l, "; %.1f draws not counted after a report until the next reset (DM_VK_OQ_STOP%s), %.1f of them counted 1 by a report before it",
                                                             (g_oqs_held - h0) / frames, g_oq_nostop ? "; off since a report came before a reset" : "", (g_oqs_heldlost - hl0) / frames);
        h0 = g_oqs_held; hl0 = g_oqs_heldlost;
    }
    r0 = g_oqs_reset; p0 = g_oqs_rep; c0 = g_oqs_const; q0 = g_oqs_q; f0 = g_oqs_full; s0 = g_oqs_skip; u0 = un; z0 = ze; ru0 = g_oqrs_reused; rm0 = g_oqrs_miss; ra0 = g_oqrs_addr; rp0 = g_oqrs_paused; g_oqs_fly = 0;
}
uint64_t guest_ns(void);
// Counter timestamps by segment (profile gpu_timestamps segment; DM_NVN_GPU_TS=segment / submission overrides it), as nvn_mtl.m's: a timestamp report also writes a GPU
// timestamp where it is recorded (TOP_OF_PIPE for TIMESTAMP_TOP, else BOTTOM_OF_PIPE), and once the submission is done each report gets the completion time less the GPU time
// from it to the submission's last report, so two reports of one submission bracket the GPU work between them (a game's dynamic resolution and frame pacing read that).
// Without it every report of a submission reads the same time (the completion)
enum { SEGQ = 128 };   // queries per submission slot
static VkQueryPool g_sqp; static int g_sq_n, g_sq_base, g_seg = -1;
static PFN_vkGetQueryPoolResults g_sq_get; static double g_sq_ns;
// Segment timestamps are read when a submission's effects run (post_run), which for a report carried to a later signal can be after its slot has been reused and its
// queries reset (a frame has more submissions than NSLOT slots). A slot keeps the results of its last SHN uses (sh_save, at the reuse, once its work is done); a report knows
// its slot's use (pop.q0)
enum { SHN = 4 };
static uint64_t g_sh[NSLOT][SHN][SEGQ]; static _Atomic uint32_t g_sh_use[NSLOT][SHN], g_slot_use[NSLOT]; static int g_slot_nq[NSLOT];
static void sh_save(unsigned slot);
static int seg_ts(void) {
    if (g_seg < 0) { const char *e = getenv("DM_NVN_GPU_TS"); g_seg = e && *e ? !strcmp(e, "segment") : DM_GAME_GPU_TS_SEGMENT;
                     VLOG("counter timestamps: %s (profile key gpu_timestamps; DM_NVN_GPU_TS=segment / submission)", g_seg ? "GPU time of their place in the submission" : "one time for the whole submission"); }
    return g_seg;
}
static uint64_t sh_get(uint32_t qi, uint32_t use, PFN_vkGetQueryPoolResults get) {   // a report's GPU time: the slot's saved results, else its query as long as the slot has not been reused
    unsigned slot = qi / SEGQ, idx = qi % SEGQ; uint64_t t = 0;
    for (int j = 0; j < SHN; j++) if (atomic_load(&g_sh_use[slot][j]) == use) return g_sh[slot][j][idx];
    if (atomic_load(&g_slot_use[slot]) == use && !get(V.dev, g_sqp, qi, 1, 8, &t, 8, VK_QUERY_RESULT_64_BIT)) {
        for (int j = 0; j < SHN; j++) if (atomic_load(&g_sh_use[slot][j]) == use) return g_sh[slot][j][idx];   // (reused meanwhile)
        return t; }
    return 0;
}
// PEANUTS(plus): DM_VK_OQ_EARLY's poller: the oldest waiting reports, in order, each written once all its queries are available (no wait); one whose queries the
// completion thread already gave back is dropped (post_run wrote it)
static void *oqe_main(void *u) {
    (void)u;
    for (;;) {
        int any = 0;
        pthread_mutex_lock(&g_oq_mu);
        while (g_oqe_t < g_oqe_h) {
            unsigned k = (unsigned)(g_oqe_t % OQE_N); uint64_t q0 = g_oqe[k].q0, q1 = g_oqe[k].q1;
            if (atomic_load_explicit(&g_oq_ready, memory_order_acquire) >= q1 + OQ_N) { g_oqe_t++; atomic_fetch_add_explicit(&g_oqes_late, 1, memory_order_relaxed); continue; }   // (given back: post_run wrote it)
            uint64_t sum = g_oqe[k].lost, r[2 * OQ_RB]; int ok = 1;
            for (uint64_t q = q0; q < q1 && ok;) {
                uint32_t s = (uint32_t)(q % OQ_N), n = (uint32_t)(q1 - q < OQ_N - s ? q1 - q : OQ_N - s); if (n > OQ_RB) n = OQ_RB;
                VkResult e = OQ.get(V.dev, OQ.pool, s, n, 16 * (size_t)n, r, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
                for (uint32_t j = 0; j < n; j++) { if (e < 0 || !r[2 * j + 1]) { ok = 0; break; } sum += r[2 * j]; }
                q += n;
            }
            if (!ok) { any = 1; break; }
            uint64_t g = guest_ns(); if (!g) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); g = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
            uint64_t rec[2] = {sum, nvn_timestamp_from_ns(g)}; memcpy((void *)(uintptr_t)g_oqe[k].addr, rec, sizeof rec);
            g_oqe_t++; atomic_fetch_add_explicit(&g_oqes_early, 1, memory_order_relaxed);
        }
        pthread_mutex_unlock(&g_oq_mu);
        struct timespec ts = {0, any ? 500000 : 1000000}; nanosleep(&ts, NULL);
    }
    return NULL;
}
void oqe_start(void) {
    if (g_oqe_th) return;
    g_oqe_th = 1; pthread_t th;
    if (!pthread_create(&th, NULL, oqe_main, NULL)) { pthread_detach(th); VLOG("occlusion reports written as soon as their queries are available (DM_VK_OQ_EARLY)"); }
}
// PEANUTS(plus): DM_VK_OQ_READ's reader (probe.c, on the game's thread, before its load of the count at a): counted, and with DM_VK_OQ_READ_WAIT a report in flight waited for
void vka_oq_read(uint64_t a) {
    unsigned i = (unsigned)(a >> 4) & (OQW_N - 1); atomic_fetch_add_explicit(&g_oqws_n, 1, memory_order_relaxed);
    if (atomic_load_explicit(&g_oqw[i].addr, memory_order_acquire) != a) atomic_fetch_add_explicit(&g_oqws_none, 1, memory_order_relaxed);
    else if (atomic_load_explicit(&g_oqw[i].done, memory_order_acquire) != atomic_load_explicit(&g_oqw[i].rec, memory_order_acquire)) {
        atomic_fetch_add_explicit(&g_oqws_fly, 1, memory_order_relaxed);
        int ms = VKA_ENV("DM_VK_OQ_READ_WAIT", 0);
        if (ms > 0) {
            struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0); uint64_t lim = (uint64_t)ms * 1000000ull, el = 0;
            while (atomic_load_explicit(&g_oqw[i].addr, memory_order_acquire) == a && atomic_load_explicit(&g_oqw[i].done, memory_order_acquire) != atomic_load_explicit(&g_oqw[i].rec, memory_order_acquire)) {
                clock_gettime(CLOCK_MONOTONIC, &t1); el = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec;
                if (el >= lim) { atomic_fetch_add_explicit(&g_oqws_tmo, 1, memory_order_relaxed); break; }
                struct timespec sl = {0, 100000}; nanosleep(&sl, NULL);
            }
            atomic_fetch_add_explicit(&g_oqws_wait, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_oqws_wns, el, memory_order_relaxed);
        }
    }
    uint64_t rec[2]; memcpy(rec, (const void *)(uintptr_t)a, sizeof rec);
    if (!rec[0]) atomic_fetch_add_explicit(&g_oqws_zero, 1, memory_order_relaxed);
    uint64_t g = guest_ns(); if (!g) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); g = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
    uint64_t now = nvn_timestamp_from_ns(g), w = rec[1] && rec[1] <= now ? nvn_timestamp_to_ns(now - rec[1]) / 1000000ull : 100000;
    atomic_fetch_add_explicit(&g_oqws_age[w < 50 ? 0 : w < 100 ? 1 : w < 200 ? 2 : w < 1000 ? 3 : 4], 1, memory_order_relaxed);
}
static void oqw_stats(char *b, size_t n, double frames) {
    static uint64_t p[11]; uint64_t c[11] = {atomic_load(&g_oqws_n), atomic_load(&g_oqws_fly), atomic_load(&g_oqws_none), atomic_load(&g_oqws_wait), atomic_load(&g_oqws_tmo), atomic_load(&g_oqws_wns), atomic_load(&g_oqws_zero),
                                            atomic_load(&g_oqws_age[0]), atomic_load(&g_oqws_age[1]), atomic_load(&g_oqws_age[2]), atomic_load(&g_oqws_age[3])};
    size_t l = strlen(b);
    if (frames > 0 && c[0] != p[0] && l + 2 < n) { double d[11]; for (int k = 0; k < 11; k++) d[k] = (double)(c[k] - p[k]) / frames;
        snprintf(b + l, n - l, "%sgame's report reads a frame (DM_VK_OQ_READ): %.1f, %.1f still in flight (%.1f waited, %.2f ms a frame, %.1f past the limit), %.1f at an address never recorded, %.1f read 0; "
                 "written <50 ms before %.1f, 50-100 %.1f, 100-200 %.1f, 200-1000 %.1f, older or never %.1f", l ? "; " : "", d[0], d[1], d[3], d[5] / 1e6, d[4], d[2], d[6], d[7], d[8], d[9], d[10], d[0] - d[7] - d[8] - d[9] - d[10]); }
    memcpy(p, c, sizeof p);
}
static void post_run(void *ops_, int n) {   // the completion thread, in submission order, before the fence reads as done
    pop *ops = ops_;
    for (int i = 0; i < n; i++) if (ops[i].kind < 1 || ops[i].kind > 6) {   // (diagnostic: an op array that is not one, see vka_dev.c's checks of the post records)
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("completion effects: op %d of %d has kind %d (address %#llx): not an op array (freed or overwritten); its effects are dropped (not freed)",
                                                                   i, n, ops[i].kind, (unsigned long long)ops[i].addr);
        return;
    }
    uint64_t g = guest_ns(); if (!g) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); g = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
    uint64_t ticks = nvn_timestamp_from_ns(g);
    uint64_t gq[SEGQ], tmax = 0; int nq = 0;   // segment timestamps: each report's GPU time, the latest of them
    for (int i = 0; i < n && g_sqp; i++) if (ops[i].kind == 2 && ops[i].v) {
        uint64_t t = sh_get(ops[i].v - 1, (uint32_t)ops[i].q0, g_sq_get);
        if (!t) { ops[i].v = 0; continue; }
        if (nq < SEGQ) { gq[nq++] = t; if (t > tmax) tmax = t; } else ops[i].v = 0;
    }
    if (atomic_load_explicit(&g_synclog, memory_order_relaxed) > 0) for (int i = 0; i < n; i++) if (ops[i].kind == 2 && ops[i].type == NVN_COUNTER_TYPE_TIMESTAMP) {
        VLOG("sync done: %d reports written at %.2f ms (the submission's GPU work done)", n, ms_now()); break; }
    // DM_VK_TS_LOG=<submissions>: what the game reads from its timestamp reports: per submission with reports, its completion time (ms on the guest clock, mod 100 s) and each
    // report's type, address and time relative to the completion (negative: earlier), as written into memory below
    static _Atomic int tslog = -1; int tsl = atomic_load(&tslog); if (tsl < 0) { tsl = VKA_ENV("DM_VK_TS_LOG", 0); atomic_store(&tslog, tsl); }
    if (tsl > 0) { char b[700], lb[160]; int k = 0, nt = 0, shown = 0; uint64_t first = 0, last = 0; lb[0] = 0;
        for (int i = 0, q = 0; i < n; i++) if (ops[i].kind == 2) { uint64_t tk = ticks; double gms = -1; if (ops[i].v && g_sqp && q < nq) { gms = (double)(tmax - gq[q]) * g_sq_ns / 1e6; uint64_t back = (uint64_t)((double)(tmax - gq[q]) * g_sq_ns); tk = nvn_timestamp_from_ns(g > back ? g - back : 0); } q += ops[i].v ? 1 : 0;
            if (ops[i].type != NVN_COUNTER_TYPE_TIMESTAMP && ops[i].type != NVN_COUNTER_TYPE_TIMESTAMP_TOP) continue;
            uint64_t ns = nvn_timestamp_to_ns(tk); if (!nt) first = ns; last = ns; nt++;
            char one[160]; snprintf(one, sizeof one, " [%s %#llx %+.2f%s%s slot %d gpu-%.2f]", ops[i].type == NVN_COUNTER_TYPE_TIMESTAMP_TOP ? "top" : "bot", (unsigned long long)ops[i].addr, ((double)ns - (double)nvn_timestamp_to_ns(ticks)) / 1e6, ops[i].v ? "" : " completion", "", ops[i].v ? (int)((ops[i].v - 1) / SEGQ) : -1, gms);
            if (shown < 4) { shown++; k += snprintf(b + k, sizeof b - (size_t)k, "%s", one); } snprintf(lb, sizeof lb, "%s", one); }
        if (nt && atomic_fetch_sub(&tslog, 1) > 0) VLOG("ts log: submission completes at %.2f ms, %d timestamp reports spanning %.2f ms (%s):%s ... last%s", fmod((double)g / 1e6, 100000.0), nt, (double)(last - first) / 1e6, g_sqp ? "segment" : "submission", b, lb); }
    for (int i = 0, q = 0; i < n; i++) {
        if (ops[i].kind == 4) { atomic_store(&g_rc_done, ops[i].addr); continue; }   // DM_VK_RC_LOG: this submission's reports up to here are written
        if (ops[i].kind == 5 || ops[i].kind == 6) { oq_done(&ops[i], ticks); continue; }   // a counted samples-passed report, queries given back (Occlusion queries)
        if (ops[i].kind == 7) { pthread_mutex_lock(&g_oq_mu); uint64_t s7 = ops[i].q0 % OQR_N, rec[2] = {g_oqr[s7].addr == ops[i].addr ? g_oqr[s7].value : 1, ticks}; pthread_mutex_unlock(&g_oq_mu);   // PEANUTS(plus): DM_VK_OQ_REUSE
                                memcpy((void *)(uintptr_t)ops[i].addr, rec, sizeof rec); continue; }
        if (ops[i].kind == 3) {   // the frame's span to here (the adaptive GPU clock floor)
            uint64_t f = ops[i].addr; unsigned k = f % 64;
            vka_floor_done(ops[i].v);
            if (atomic_load(&g_fstart_f[k]) == f) { uint64_t t0 = atomic_load(&g_fstart[k]), t1 = now_ns(); if (t1 > t0) vka_floor_span(f, t1 - t0); }
            continue;
        }
        if (ops[i].kind == 2 && ops[i].v) {   // a segment timestamp: the completion time less the GPU time from this report to the last
            // PEANUTS(plus): DM_VK_TS_SCALE_PCT (live, 100): the GPU time between reports scaled before the game reads it; a game whose dynamic resolution holds its GPU time under
            // a budget then draws larger (Splatoon Raiders sat at its 50 % floor, 768x432 of a 1536x864 window, at 14.5 ms of a 16.7 ms frame)
            uint64_t back = (uint64_t)((double)(tmax - gq[q++]) * g_sq_ns * VKA_ENV("DM_VK_TS_SCALE_PCT", 100) / 100.0); uint64_t tk = nvn_timestamp_from_ns(g > back ? g - back : 0), tt = ops[i].type;
            uint64_t rec[2] = {DM_GAME_RENDER_COND ? 0 : tk, tk}; (void)tt;
            memcpy((void *)(uintptr_t)ops[i].addr, rec, sizeof rec); continue;
        }
        if (ops[i].kind == 1) { volatile uint32_t *v = (volatile uint32_t *)(uintptr_t)ops[i].addr; if (ops[i].mode == NVN_EVENT_SIGNAL_MODE_ADD) *v += ops[i].v; else *v = ops[i].v;
                                vka_qtrace(QT_LAND, 0, vka_done(), 0, ops[i].mode, ops[i].v, *v, 0, v); }
        else {
            // A timestamp report's counter: the time, or 0 under render_cond (as on the GPU, nvn_mtl.m rc_value). Samples passed not counted (oq_report: DM_VK_OCCLUSION=0, no query
            // pool, no reset before it, no GPU): 1, so occlusion culling keeps everything visible
            uint64_t t = ops[i].type, rec[2] = {t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP ? (DM_GAME_RENDER_COND ? 0 : ticks) : t == NVN_COUNTER_TYPE_SAMPLES_PASSED ? 1 : 0, ticks};
            memcpy((void *)(uintptr_t)ops[i].addr, rec, sizeof rec);
        }
    }
    free(ops);
}

// ---------- GPU time ----------
// A timestamp at the top and the bottom of each part of a submission (chunk: a submission goes to the queue in up to NCHUNK + 1 parts, two queries per part in the slot's
// range); once the slot's fence is done the parts' busy times go to the frame the submission was recorded in, which hle_nvn.c reads 8 frames later (mtl_gpu_ms: the
// [longframe] lines, the frame statistics). The queue runs one part after another, so the sum is the frame's GPU busy time. Busy is counted per part: with one pair for the
// whole submission (before 2026-11-03) the GPU's idle time between parts, while the replay thread was still recording the next one (a pipeline compiled, a texture
// deswizzled, the encoder held up), counted as GPU time, and frames stalled on the CPU looked GPU-bound in the [longframe] lines (200-980 ms "GPU" spikes with no new
// pipeline). The span (first part's top to the last part's bottom) is kept beside it: span minus busy is the time the GPU waited for the recording (vka_gpu_span_ms).
// Without timestamps on the queue the frame reads -1 (no GPU time) instead of 0
static struct { PFN_vkCreateQueryPool create; PFN_vkCmdResetQueryPool reset; PFN_vkCmdWriteTimestamp write; PFN_vkGetQueryPoolResults get; } qf;
static VkQueryPool g_qp; static int g_ts_ok = -1; static double g_ts_ns;   // nanoseconds per tick
enum { GRING = 64 };
static struct { _Atomic uint64_t frame, ns, t0, t1, span; _Atomic int pending; } g_gpu[GRING];
// Each submission's first GPU start and last GPU end on the host's clock (CLOCK_MONOTONIC ns) by the frame the worker replays it for (g_job_frame, as the frame's
// recording start g_fstart), for the pace line (vka_gpu_frame_host); g_gpu is keyed by g_frame at the recording, which the [longframe] lines and the frame step read.
// The device's clock goes onto the host's through calibrated timestamps (cal_update) when the driver has them; otherwise through the parts' hand-over times: a part's
// top cannot come before the replay handed it to the queue (g_part_cpu), so the largest (hand-over - top) over a submission's parts is a lower bound of the offset, close
// to it whenever a part found the GPU idle. Times from that bound are early by at most the bound's error: a GPU start at least that late, a completion lag at most that long
static uint64_t g_slot_jframe[8]; static _Atomic uint64_t g_gj_f[64], g_gj_t0[64], g_gj_t1[64];
static _Atomic int64_t g_cal_off; static _Atomic int g_cal_ok = -1;   // (cal_update, below)
static void probe_begin(VkCommandBuffer cb, unsigned k, uint64_t frame); static void probe_end(VkCommandBuffer cb);   // (Start probe, below)
static uint64_t g_part_cpu[NSLOT][NCHUNK + 1];   // [slot][part]: now_ns when the replay handed the part to the queue (chunk, sub_commit)
static void gj_note(uint64_t f, uint64_t t0, uint64_t t1) {
    unsigned k = f % 64;
    if (atomic_load(&g_gj_f[k]) != f) { atomic_store(&g_gj_f[k], 0); atomic_store(&g_gj_t0[k], t0); atomic_store(&g_gj_t1[k], t1); atomic_store(&g_gj_f[k], f); return; }
    if (t0 < atomic_load(&g_gj_t0[k])) atomic_store(&g_gj_t0[k], t0);
    if (t1 > atomic_load(&g_gj_t1[k])) atomic_store(&g_gj_t1[k], t1);
}
static uint64_t g_slot_frame[8]; static uint8_t g_slot_ts[8]; static uint32_t g_slot_parts[8]; static uint32_t g_part_seen;
enum { QPS = 2 * (NCHUNK + 1) };   // queries a slot: a top and a bottom per part
static int ts_init(void) {
    if (g_ts_ok >= 0) return g_ts_ok;
    g_ts_ok = 0;
    uint32_t nq = 0; vk.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, NULL);
    VkQueueFamilyProperties qp[16]; if (nq > 16) nq = 16; vk.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, qp);
    if (V.qf >= nq || !qp[V.qf].timestampValidBits || V.props.limits.timestampPeriod <= 0) { VRED("GPU time: the queue has no timestamps"); return 0; }
    qf.create = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool"); qf.reset = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
    qf.write = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp"); qf.get = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = NSLOT * QPS};
    if (!qf.create || !qf.reset || !qf.write || !qf.get || qf.create(V.dev, &ci, NULL, &g_qp)) { VRED("GPU time: no timestamp query pool"); return 0; }
    g_ts_ns = V.props.limits.timestampPeriod; g_ts_ok = 1;
    VLOG("GPU time: timestamps at %.2f ns a tick", g_ts_ns);
    return 1;
}
static void gpu_tag_begin(uint64_t f) {
    unsigned k = f % GRING;
    if (atomic_load(&g_gpu[k].frame) != f) { atomic_store(&g_gpu[k].frame, f); atomic_store(&g_gpu[k].ns, 0); atomic_store(&g_gpu[k].pending, 0); atomic_store(&g_gpu[k].t0, UINT64_MAX); atomic_store(&g_gpu[k].t1, 0); atomic_store(&g_gpu[k].span, 0); }
    atomic_fetch_add(&g_gpu[k].pending, 1);
}
static void gpu_slot_done(unsigned slot) {   // the slot's fence is done: its two timestamps are there
    if (!g_slot_ts[slot]) return;
    g_slot_ts[slot] = 0;
    uint32_t np = g_slot_parts[slot] ? g_slot_parts[slot] : 1; if (np > NCHUNK + 1) np = NCHUNK + 1;
    uint64_t f = g_slot_frame[slot], t[QPS]; unsigned k = f % GRING;
    int ok = !qf.get(V.dev, g_qp, slot * QPS, 2 * np, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT);
    if (ok && t[2 * np - 1] > t[0]) {
        int64_t off = INT64_MIN; int cal = atomic_load(&g_cal_ok) == 1;
        if (cal) off = atomic_load(&g_cal_off);
        else for (uint32_t i = 0; i < np; i++) if (g_part_cpu[slot][i]) { int64_t o = (int64_t)g_part_cpu[slot][i] - (int64_t)(t[2 * i] * g_ts_ns); if (o > off) off = o; }
        if (off != INT64_MIN) {
            gj_note(g_slot_jframe[slot], (uint64_t)((int64_t)(t[0] * g_ts_ns) + off), (uint64_t)((int64_t)(t[2 * np - 1] * g_ts_ns) + off));
            // DM_VK_PARTLOG: every part of the submission on the host's clock, ms after the first part's hand-over: handed over, GPU top..bottom (where the frame's GPU time goes,
            // and whether the GPU waited for a part or a part waited for the GPU)
            if (VKA_ENV("DM_VK_PARTLOG", 0)) {
                char b[2600]; size_t o = 0; double c0 = (double)g_part_cpu[slot][0];
                o += (size_t)snprintf(b, sizeof b, "GPU parts of a submission of frame %llu (ms after part 1 was handed over; GPU clock %s): ", (unsigned long long)g_slot_jframe[slot], cal ? "calibrated" : "from the hand-overs");
                for (uint32_t i = 0; i < np && o < sizeof b; i++) {
                    double a = ((double)((int64_t)(t[2 * i] * g_ts_ns) + off) - c0) / 1e6, z = ((double)((int64_t)(t[2 * i + 1] * g_ts_ns) + off) - c0) / 1e6;
                    o += (size_t)snprintf(b + o, sizeof b - o, "%s%u: in %.1f, GPU %.1f-%.1f (%.1f)", i ? "; " : "", i + 1, g_part_cpu[slot][i] ? ((double)g_part_cpu[slot][i] - c0) / 1e6 : -1.0, a, z, z - a);
                }
                VLOG("%s", b);
            }
        }
    }
    if (atomic_load(&g_gpu[k].frame) != f) return;
    if (ok && t[2 * np - 1] > t[0]) {
        // Busy: each part from its top (or the previous part's bottom, when the part's top was written while the previous part still ran) to its bottom
        uint64_t busy = 0, prev = 0, pmax = 0; uint32_t imax = 0;
        for (uint32_t i = 0; i < np; i++) { uint64_t a = t[2 * i] > prev ? t[2 * i] : prev, b = t[2 * i + 1]; if (b > a) { busy += b - a; if (b - a > pmax) { pmax = b - a; imax = i; } } if (b > prev) prev = b; }
        // A part's GPU time is what a driver's long-command watchdog sees (the kernel ends a submission that runs too long and the device is lost): the longest ones logged
        double pms = pmax * g_ts_ns / 1e6; static double logged = 200;
        if (pms >= logged) { logged = pms * 1.25; VLOG("GPU time: a part ran %.1f ms (part %u of %u of a submission of frame %llu; the longest so far)", pms, imax + 1, np, (unsigned long long)f); }
        uint64_t s0 = (uint64_t)(t[0] * g_ts_ns), s1 = (uint64_t)(t[2 * np - 1] * g_ts_ns);
        atomic_fetch_add(&g_gpu[k].ns, (uint64_t)(busy * g_ts_ns)); atomic_fetch_add(&g_gpu[k].span, s1 - s0);
        if (s0 < atomic_load(&g_gpu[k].t0)) atomic_store(&g_gpu[k].t0, s0);
        if (s1 > atomic_load(&g_gpu[k].t1)) atomic_store(&g_gpu[k].t1, s1);
    }
    atomic_fetch_sub(&g_gpu[k].pending, 1);
}
double mtl_gpu_ms(uint64_t f) {
    unsigned k = f % GRING;
    if (atomic_load(&g_gpu[k].frame) != f || atomic_load(&g_gpu[k].pending)) return -1;
    return atomic_load(&g_gpu[k].ns) / 1e6;
}
// The submissions' spans of frame f (first part's start to last part's end, summed over its submissions): above mtl_gpu_ms by the time the GPU waited for the recording; -1 = not in yet
double vka_gpu_span_ms(uint64_t f) {
    unsigned k = f % GRING;
    if (atomic_load(&g_gpu[k].frame) != f || atomic_load(&g_gpu[k].pending)) return -1;
    return atomic_load(&g_gpu[k].span) / 1e6;
}
int mtl_gpu_span(uint64_t f, uint64_t *t0, uint64_t *t1) { (void)f; if (t0) *t0 = 0; if (t1) *t1 = 0; return 0; }   // (the Mac's: its hle_nvn.c users want the Mac's clock)
// GPU time on the host's clock (VK_{KHR,EXT}_calibrated_timestamps): CLOCK_MONOTONIC (now_ns) less the device's time in ns, measured again every 256 submissions (cal_update,
// at a submission's start). The pace line then tells when a frame's GPU work began against when its recording began, and when its completion was seen against its GPU end:
// whether the GPU starts on a frame's first parts while the rest is recorded (vka_chunk.h), and how late the completion path sees the end. 0 = none (no extension, or the
// driver refused the clock pair)
static void cal_update(void) {
    static unsigned n; if (!V.calib || !g_ts_ok || (n++ % 256 && atomic_load(&g_cal_ok) >= 0) || atomic_load(&g_cal_ok) == 0) return;
    VkCalibratedTimestampInfoKHR ci[2] = {{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR}, {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR}};
    uint64_t t[2] = {0, 0}, dev = 0; VkResult r = ((PFN_vkGetCalibratedTimestampsKHR)V.calib)(V.dev, 2, ci, t, &dev);
    if (r || !t[0] || !t[1]) { if (atomic_exchange(&g_cal_ok, 0) != 0) VLOG("GPU time on the host's clock: not available (calibrated timestamps %d)", r); return; }
    atomic_store(&g_cal_off, (int64_t)t[1] - (int64_t)((double)t[0] * g_ts_ns));
    if (atomic_exchange(&g_cal_ok, 1) < 0) VLOG("GPU time on the host's clock: calibrated timestamps (deviation %.1f us)", dev / 1e3);
}
// Frame f's first GPU start and last GPU end on CLOCK_MONOTONIC (ns); 0 = not known, 1 = calibrated, 2 = from the parts' hand-overs (see g_gj)
int vka_gpu_frame_host(uint64_t f, uint64_t *start, uint64_t *end) {
    unsigned k = f % 64; *start = *end = 0;
    if (atomic_load(&g_gj_f[k]) != f) return 0;
    uint64_t t0 = atomic_load(&g_gj_t0[k]), t1 = atomic_load(&g_gj_t1[k]);
    if (atomic_load(&g_gj_f[k]) != f || !t1) return 0;
    *start = t0; *end = t1; return atomic_load(&g_cal_ok) == 1 ? 1 : 2;
}

void vka_perf_thread(int nice);   // vka_perf.c
// What each recent submission held, by fence, for the [RED] lines of a GPU hang (vka_dev.c hang_declare): every submission from the first one not done (fence) on, with
// how long before the hang it was handed to the queue (a device loss leaves the timeline unreadable: fence is then the first after the last one published done)
enum { NHREC = 16 };
static struct { uint64_t fence, frame, queue, draws, ops, skipped, t_ns, sub_ns; } g_hrec[NHREC];
static uint64_t g_sub_draws0, g_sub_ops0, g_sub_skip0, g_sub_t0;
void vka_exec_hang_report(uint64_t fence) {
    uint64_t t = now_ns();
    for (uint64_t f = fence; f < fence + NHREC; f++) {
        int i = (int)(f % NHREC); if (g_hrec[i].fence != f) continue;
        // sub_ns 0: its commit had not returned from the submit yet (the submit that failed is this one's), so nothing of it after its last part split went to the queue.
        // (Printed as "-1.00 s before" until 2026-11-10.) A submission cut at a GPU wait is entered at each of its commits: these are its latest
        char when[96];
        if (g_hrec[i].sub_ns) snprintf(when, sizeof when, "its latest commit handed to the queue %.2f s before", (t - g_hrec[i].sub_ns) / 1e9);
        else snprintf(when, sizeof when, "its latest commit is the submit that failed (not handed to the queue)");
        VRED("GPU hang: submission %llu (frame %llu, queue serial %llu): %llu draws, %llu clears / copies, %llu skipped, recorded in %.2f ms, %s",
             (unsigned long long)g_hrec[i].fence, (unsigned long long)g_hrec[i].frame, (unsigned long long)g_hrec[i].queue, (unsigned long long)g_hrec[i].draws,
             (unsigned long long)g_hrec[i].ops, (unsigned long long)g_hrec[i].skipped, g_hrec[i].t_ns / 1e6, when); }
    unsigned k = (g_slot_i - 1) % NSLOT;
    if (g_slot_ts[k]) VRED("GPU hang: the submission being recorded (frame %llu) had handed %u parts to the queue, %u of them seen finished", (unsigned long long)g_slot_frame[k],
                           g_slot_parts[k] - 1, g_part_seen);
    vka_qtrace_dump();   // the scheduler's and the submissions' last events (vka_worker.c, DM_VK_QS_TRACE)
}

// Where a submission's recording time goes besides its draws, for the pace line (vka_exec_phases, cumulative ns): mtl_sub_begin (the slot's fence, the segment joins,
// the command buffer's reset and begin, the texture re-uploads and descriptor table updates of vka_tex_prepare: the "prepare" part, timed apart) and the commit (the pass
// end, the encoder's drain, the command buffer's end, the submit). The start's own parts are timed apart too (vka_exec_begin_parts): the wait for the command buffer
// slot's fence, which is the replay thread blocked on the GPU (the slot's last submission, NSLOT commits back, not finished), not CPU work; and vka_mem_join_due (its
// queue-idle wait, vka_mem_join_stats, and the join scan and work). A player's Ocarina of Time log had "submission start" 171 ms of a 208 ms recording a frame with the
// replay thread on a core 34 ms: read as one number it looked like the joins' scan or the texture pool's work, and was the slot waits
static uint64_t g_t_begin, g_t_prep, g_t_commit, g_t_slot, g_t_join;
static _Atomic int g_rec_tid;   // the thread that records submissions (the replay worker, or the submitting thread inline): the pace line's thread statistics
void vka_exec_phases(uint64_t *begin, uint64_t *prep, uint64_t *commit) { *begin = g_t_begin; *prep = g_t_prep; *commit = g_t_commit; }
void vka_exec_begin_parts(uint64_t *slot, uint64_t *join) { *slot = g_t_slot; *join = g_t_join; }
// the commit's parts (cumulative ns): waiting for the encoder thread to make every call, the upload batches' flush and throttle, vkQueueSubmit (vka_submit)
static uint64_t g_t_cm_enc, g_t_cm_up, g_t_cm_sub;
void vka_exec_commit_parts(uint64_t *enc, uint64_t *up, uint64_t *sub) { *enc = g_t_cm_enc; *up = g_t_cm_up; *sub = g_t_cm_sub; }
int vka_rec_tid(void) { return atomic_load_explicit(&g_rec_tid, memory_order_relaxed); }
// The recording thread's priority (DM_VK_REPLAY_NICE, live from the next submission; default -8, the encoder's and the completion thread's; 0 = as the thread was made, as
// before: the priority of the game thread that started it, -4 for a guest thread on Android; the log line says which it was). The replay worker records the frame the game waits for, beside the game's own busy threads at the same priority: a core
// they share went to them about as often as to the replay (Donkey Kong Bananza's level: the replay's recording took 40-45 ms of wall time a frame for 29-35 ms of CPU)
#include <sys/resource.h>
#include <errno.h>
#include <unistd.h>
static void replay_nice(void) {
    static int tid, orig, cur = 1000;
    int t = gettid(); if (t != tid) { tid = t; errno = 0; int p = getpriority(PRIO_PROCESS, 0); orig = errno ? 0 : p; cur = 1000; }   // (a new recording thread: its own priority first)
    int want = VKA_ENV("DM_VK_REPLAY_NICE", -8); if (want < -20 || want > 19) want = -8;
    if (want == cur) return;
    int nice = want ? want : orig;
    if (setpriority(PRIO_PROCESS, 0, nice)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 2) VRED("replay thread priority %d (DM_VK_REPLAY_NICE): errno %d", nice, errno); }
    else { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOG("replay thread %d: priority %d (was %d; DM_VK_REPLAY_NICE=%d)", t, nice, orig, want); }
    cur = want;
}
// A submission cut at a GPU wait (vka_qsched.h) goes on in a submission of the replay's own once its producer has been replayed. It is still the game's one submission:
// the texture work of a submission's start (vka_tex_prepare: re-uploads of textures the CPU wrote, the texture pool's table, the scans over every live image) was done at
// its first part, at or after the game submitted it, and the CPU's writes since belong to the game's later submissions, whose own start takes them. Done again at each
// continuation it cost Mario Kart World 1.8.0, which parks 6 times a frame (5 of them after a cut), ~0.7 ms each on the Adreno 840 phone: 9 submissions a frame
// instead of 4, texture prepare 6.8 ms a frame instead of 3.9
static void sh_save(unsigned slot) {   // the slot's last use is done: its segment timestamps are read before its queries are reset
    uint32_t use = atomic_load(&g_slot_use[slot]); int nq = g_slot_nq[slot];
    if (!g_sqp || !use || nq <= 0) return;
    int j = (int)(use % SHN); atomic_store(&g_sh_use[slot][j], 0);
    for (int i = 0; i < nq && i < SEGQ; i++) { uint64_t t = 0; if (g_sq_get(V.dev, g_sqp, (uint32_t)(slot * SEGQ + (unsigned)i), 1, 8, &t, 8, VK_QUERY_RESULT_64_BIT)) t = 0; g_sh[slot][j][i] = t; }
    atomic_store(&g_sh_use[slot][j], use); g_slot_nq[slot] = 0;
}
static int g_sub_cont;
void vka_rp_sub_cont(int on) { g_sub_cont = on != 0; }
void vka_rp_sub_begin(uint64_t reserved) {   // PEANUTS: known before texture prepare, not only when replaying the first handle
    int cont = g_sub_cont; g_sub_cont = 0;
    uint64_t tb0 = now_ns();
    vka_perf_thread(0); vka_ctl_sub();
    { void vka_prof_arm(void); vka_prof_arm(); }   // DM_VK_PROF_SAMPLE (vka_perf.c)
    atomic_store_explicit(&g_rec_tid, gettid(), memory_order_relaxed); replay_nice();
    { uint64_t f = g_job_frame_set ? g_job_frame : g_frame; if (atomic_load(&g_fstart_f[f % 64]) != f) { atomic_store(&g_fstart[f % 64], now_ns()); atomic_store(&g_fstart_f[f % 64], f); } }
    g_npost = 0; g_rc_rec = 0; g_cb = VK_NULL_HANDLE;
    if (!vka_init()) return;
    vka_gpu_floor();
    if (vka_hung()) { VRED_ONCE("GPU hang: submissions from now on run their effects without the GPU"); return; }   // no command buffer: mtl_sub_commit takes the CPU path
    { uint64_t tj0 = now_ns(); vka_mem_join_due(); g_t_join += now_ns() - tj0; }   // parts of a pool placed by parts that a range given to the GPU lies across, joined into one (vka_mem.c "Joining parts"): before anything is recorded
    g_sub_draws0 = g_stat_draws; g_sub_ops0 = g_stat_ops; g_sub_skip0 = g_stat_skipped; g_sub_t0 = now_ns(); g_n_sub++; g_rc_rec = 1;
    if (!g_pool && g_spm < 0) {
        g_rcp = (PFN_vkResetCommandPool)vk.vkGetDeviceProcAddr(V.dev, "vkResetCommandPool");
        g_spm = VKA_ENV("DM_VK_SLOT_POOL", 0) && VKA_ENV("DM_VK_RECORD_THREADS", 1) <= 1 && g_rcp;   // (default 0 since 0.1.3-plus9; never with encoder lanes: a slot's parts come from several lanes' pools)
        for (int i = 0; g_spm && i < NSLOT; i++) {
            VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = V.qf};
            VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            if (vk.vkCreateCommandPool(V.dev, &pi, NULL, &g_spool[i]) || ((ai.commandPool = g_spool[i]), vk.vkAllocateCommandBuffers(V.dev, &ai, &g_slot[i].cb))) {
                VRED("command buffer slot pools not made: one pool"); g_spm = 0; g_slot[i].cb = VK_NULL_HANDLE; }   // (the pools made stay unused)
        }
        if (g_spm) g_pool = g_spool[0];   // (made)
        VLOG("command buffers: %s", g_spm ? "a pool per slot, reset as a whole (DM_VK_SLOT_POOL=0: one pool, each buffer reset)" : "one pool, each buffer reset");
    }
    if (!g_pool) {
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
        VkCommandBuffer cbs[NSLOT];
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = NSLOT};
        if (vk.vkCreateCommandPool(V.dev, &pi, NULL, &g_pool) || ((ai.commandPool = g_pool), vk.vkAllocateCommandBuffers(V.dev, &ai, cbs))) { VRED("submission command buffers not made"); g_pool = VK_NULL_HANDLE; return; }
        for (int i = 0; i < NSLOT; i++) g_slot[i].cb = cbs[i];
    }
    unsigned k = g_slot_i++ % NSLOT;
    // A slot whose last commit went without a timeline signal (handed over while a lower fence was parked at a GPU wait, vka_qsched.h) waits for its own fence: its
    // timeline value comes only with a later commit, which this thread makes (waiting for it would wait forever), and is reached only once all work up to that later
    // commit is done (waiting for that tied the recording to the GPU: on the Honor Ocarina of Time's submission start took 20 ms a frame instead of 1.5, 2026-11-09)
    uint64_t ts0 = now_ns();
    if (g_slot[k].vf_on) {
        if (vk.vkWaitForFences(V.dev, 1, &g_slot[k].vf, VK_TRUE, vka_hang_ns())) VRED_ONCE("a command buffer slot's fence was not reached in the hang time: reused anyway");
        vk.vkResetFences(V.dev, 1, &g_slot[k].vf); g_slot[k].vf_on = 0;
        if (g_slot_ts[k]) gpu_slot_done(k);   // its GPU times are there (its timeline fence may come later)
    } else if (g_slot[k].fence) vka_wait_done(g_slot[k].fence, UINT64_MAX);
    g_t_slot += now_ns() - ts0;
    sh_save(k);   // the slot's segment timestamps, kept for reports whose effects run later (carried to a signal), before this use resets them
    uint64_t done = vka_done();
    for (unsigned i = 0; i < NSLOT; i++) if (g_slot_ts[i] && g_slot[i].fence <= done) gpu_slot_done(i);
    g_cb = g_slot[k].cb;
    if (g_spm) g_rcp(V.dev, g_spool[k], 0);   // the slot's buffers, its parts' too: its last submission is done (above)
    else vk.vkResetCommandBuffer(g_cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(g_cb, &bi);
    vka_gbar_cb(g_cb);   // the game's barriers between dispatches (vka_gbar.c) follow this command buffer
    if (ts_init()) {
        cal_update();
        qf.reset(g_cb, g_qp, k * QPS, QPS); qf.write(g_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_qp, k * QPS);
        probe_begin(g_cb, k, g_job_frame_set ? g_job_frame : g_frame);   // DM_VK_START_PROBE
        // The frame the GPU time goes to (mtl_gpu_ms: the frame step's GPU cost, the [longframe] lines): the frame the game submitted this in (g_job_frame), not the frame
        // the game is at when the replay worker gets to it. The worker runs a frame behind, so two submissions recorded while the game was at one frame were both counted
        // there and the frame before got none: Breath of the Wild on the AYN Thor read 29 ms of GPU time for one frame (two frames' 15) and the frame step's probes back to
        // 60 fps failed on that cost ("GPU 1.74" vsyncs, 2026-11-17). DM_VK_GPU_TIME_JOB=0 (live): the frame at recording, as before
        uint64_t gf = g_job_frame_set && VKA_ENV("DM_VK_GPU_TIME_JOB", 1) ? g_job_frame : g_frame;
        g_slot_frame[k] = gf; g_slot_jframe[k] = g_job_frame_set ? g_job_frame : g_frame; memset(g_part_cpu[k], 0, sizeof g_part_cpu[k]); g_slot_ts[k] = 1; g_slot_parts[k] = 1; g_part_seen = 0; gpu_tag_begin(gf);
        g_sq_n = 0; g_sq_base = (int)k * SEGQ; g_slot_nq[k] = 0; atomic_fetch_add(&g_slot_use[k], 1);
        if (seg_ts() && !g_sqp) {
            VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = NSLOT * SEGQ};
            if (qf.create(V.dev, &ci, NULL, &g_sqp)) { g_sqp = VK_NULL_HANDLE; g_seg = 0; VRED("segment timestamps: no query pool: one time for the whole submission"); }
            g_sq_get = qf.get; g_sq_ns = g_ts_ns;
        }
        if (g_sqp) qf.reset(g_cb, g_sqp, (uint32_t)g_sq_base, SEGQ);
    }
    vka_gp_sub_begin(g_cb, g_frame);
    vka_enc_start(g_cb);
    vka_barrier(g_cb);   // the host's writes to guest memory before this submission (made available by the submit), and earlier submissions' writes
    if (!cont) { uint64_t tp0 = now_ns(); vka_tex_prepare(g_cb, reserved ? reserved : vka_fence_last() + 1); g_t_prep += now_ns() - tp0;   // PEANUTS: inline submits are serialized; their commit takes the next fence
                 vka_barrier(g_cb); }   // the re-uploads of CPU-written textures before the submission's draws read them
    vka_draw_sub_begin(g_cb, k);
    { void vka_pso_pause(int on); vka_pso_pause(0); }   // the game submits: resumed (mtl_drain paused the pipeline threads)
    // PEANUTS: 150 (was 600; with DM_VK_CHUNK_PASS 150): the GPU waits for the first part while the rest is recorded, and a game that submits frame N+1 only after frame
    // N's GPU work (Breath of the Wild) leaves it idle that long every frame; the GPU then also ran under the clock governor's step-up (81 % busy at 550-615 MHz). Breath of
    // the Wild's field on the Thor (Turnip): 47.2 -> 52.5 fps, head 3.4 -> 1.9 ms, GPU clock 615 -> 680 MHz; 64 for the in-pass split was worse (39 fps), 100 and 250 a
    // little worse than 150 (2026-11-21). PEANUTS(plus): measured upstream without the recording-time rule below (DM_VK_CHUNK_US); 0.1.3-plus21 had 600 / 600
    g_chunk_draws = VKA_ENV("DM_VK_CHUNK", 150);   // live: from the next submission
    g_chunk_us = VKA_ENV("DM_VK_CHUNK_US", 1000);   // (vka_chunk.h)
    g_chunk_us_first = VKA_ENV("DM_VK_CHUNK_US_FIRST", 300);
    g_nx = 0; g_chunk_d0 = g_stat_draws; g_chunk_t0 = now_ns();
    g_parts_cut = 0; vkl_reset(&g_ord);   // (no lane has work: the last commit drained them)
    g_t_begin += now_ns() - tb0;
}

// A long submission goes to the queue in parts, so the GPU starts on its first passes while the rest is recorded: before the first pass after DM_VK_CHUNK draws (default
// 150, PEANUTS: was 600; 0 = one part) of the part in progress, the part is ended and submitted without a signal, and the submission goes on in the slot's next command buffer. The parts run
// in order on the one queue, and the barriers recorded in a part cover what later parts do (submission order); only the last part signals the submission's fence.
// On the Adreno 840 phone, Donkey Kong Bananza's level recorded ~45 ms a frame before its GPU work (~30 ms) began, and the game waited for that frame's fence (@sync_ms ~64)
typedef struct { VkCommandBuffer cb; uint32_t q; uint64_t gate; int pooled; uint32_t ord; } part_arg;   // ord: the part's number in its submission (part_submit's turn)   // pooled: reset with its slot's pool (DM_VK_SLOT_POOL)   // q: the part's bottom (part_submit) or top (part_begin) timestamp query, UINT32_MAX = none; gate: see g_gate_next
// A gate (vka_qsched.h "Waits for the CPU", vka_dev.c "Gates"): the replay's next submission to the queue waits for this value of the gate semaphore (0: none)
static uint64_t g_gate_next;
static uint64_t gate_take(void) { uint64_t g = g_gate_next; g_gate_next = 0; return g; }
// The parts go to the queue in their order. With encoder lanes (DM_VK_RECORD_THREADS) consecutive parts are ended on different threads, so a part's submit waits until
// the part before it has been submitted (g_ord, vka_lanes.h; reset at the submission's start, when no lane has work). The commit (the last part) follows vka_enc_stop,
// which drains every lane
static void part_submit(const void *a) {   // the part ends and goes to the queue (on the encoder thread when it is on)
    part_arg pa; memcpy(&pa, a, sizeof pa); VkCommandBuffer cb = pa.cb;
    if (pa.q != UINT32_MAX) qf.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, pa.q);
    VkResult r = vk.vkEndCommandBuffer(cb);
    VkSemaphore gs = vka_gate_sem(); VkPipelineStageFlags gst = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (pa.ord) vkl_wait(&g_ord, pa.ord);
    if (!r) r = vka_submit(cb, 0, pa.gate && gs ? 1 : 0, &gs, &pa.gate, &gst, VK_NULL_HANDLE);
    if (pa.ord) vkl_done(&g_ord, pa.ord);
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("part of a submission: %d", r); vka_qtrace(QT_SUBMIT_ERR, 0, 0, 0, (uint32_t)r, 0, 0, 0, NULL); }
}
static void part_begin(const void *a) {
    part_arg pa; memcpy(&pa, a, sizeof pa); VkCommandBuffer cb = pa.cb;
    if (!pa.pooled) vk.vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(cb, &bi);
    if (pa.q != UINT32_MAX) qf.write(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_qp, pa.q);
}
// The parts of the submission in progress the GPU has finished, read without waiting at each new part: a part that ran long is logged while the submission is still being
// recorded (gpu_slot_done reads them all only once its fence is reached, which a lost device never is)
static void parts_peek(unsigned k) {
    uint32_t np = g_slot_parts[k];
    while (g_slot_ts[k] && g_part_seen + 1 < np) {
        uint64_t t[2];
        if (qf.get(V.dev, g_qp, k * QPS + 2 * g_part_seen, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT)) break;   // (VK_NOT_READY: not run yet)
        double ms = t[1] > t[0] ? (t[1] - t[0]) * g_ts_ns / 1e6 : 0;
        static uint64_t t00; if (!g_part_seen) t00 = t[0];
        if (ms >= 200 || VKA_ENV("DM_VK_PARTLOG", 0)) VLOG("GPU time: part %u of the submission of frame %llu being recorded ran %.1f ms (top to bottom; its top %.3f s after the first part's; read at %.3f s)",
                                                         g_part_seen + 1, (unsigned long long)g_slot_frame[k], ms, (t[0] - t00) * g_ts_ns / 1e9, now_ns() / 1e9);
        g_part_seen++;
    }
}
static uint64_t g_cur_fence;   // (below)
static void chunk(void) {
    unsigned k = (g_slot_i - 1) % NSLOT;
    parts_peek(k);
    if (g_nx >= NCHUNK) return;
    int ln = vka_enc_lane_next(), nl = vka_enc_lanes();   // the lane that records the next part (0 without lanes)
    if (g_slot[k].x[g_nx] && g_slot[k].xl[g_nx] != ln) {   // made from another lane's pool (the lanes changed): given back to it
        int ol = g_slot[k].xl[g_nx]; vka_enc_sync_lane(ol);
        PFN_vkFreeCommandBuffers fcb = (PFN_vkFreeCommandBuffers)vk.vkGetDeviceProcAddr(V.dev, "vkFreeCommandBuffers"); if (fcb) fcb(V.dev, ol == 0 && g_spm == 1 ? g_spool[k] : lane_pool(ol), 1, &g_slot[k].x[g_nx]);
        g_slot[k].x[g_nx] = VK_NULL_HANDLE;
    }
    if (!g_slot[k].x[g_nx]) {
        if (nl > 1) vka_enc_sync_lane(ln); else vka_enc_sync();   // the pool: not while an encoder thread records into one of its command buffers
        VkCommandPool pl = g_spm == 1 ? g_spool[k] : lane_pool(ln);
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pl, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (!pl || vk.vkAllocateCommandBuffers(V.dev, &ai, &g_slot[k].x[g_nx])) { g_slot[k].x[g_nx] = VK_NULL_HANDLE; g_nx = NCHUNK; return; }
        g_slot[k].xl[g_nx] = (int8_t)ln;
    }
    VkCommandBuffer next = g_slot[k].x[g_nx++];
    // The part's bottom and the next part's top timestamps (the slot's queries were reset at the submission's start, in its first part)
    uint32_t part = g_slot_parts[k]; int ts = g_slot_ts[k] && part < NCHUNK + 1;
    part_arg pe = {g_cb, ts ? k * QPS + 2 * (part - 1) + 1 : UINT32_MAX, gate_take(), 0, ++g_parts_cut}, pb = {next, ts ? k * QPS + 2 * part : UINT32_MAX, 0, g_spm == 1, 0};
    if (ts) { g_slot_parts[k] = part + 1; g_part_cpu[k][part - 1] = now_ns(); }
    if (VKA_ENV("DM_VK_PARTLOG", 0)) { char zb[400]; vka_rp_zstats(zb, sizeof zb);
        VLOG("part %u of the submission of frame %llu ended at %.3f s: %llu draws%s", part, (unsigned long long)g_frame, now_ns() / 1e9, (unsigned long long)(g_stat_draws - g_chunk_d0), zb); }
    vka_gbar_settle(g_cb);   // a game barrier left pending (vka_gbar.c), in this part: it covers the parts after it
    vka_ub_flush();          // PEANUTS: flush outside-pass deferred inline uniform updates before part submit
    vka_up_flush(); vka_up_throttle();   // the upload batch goes first: the part may use what it made (vka_dev.c "Upload batches")
    vka_tex_gw_part();   // PEANUTS(upstream-candidate): the part's GPU writes are on the queue from here (vka_tex.c gw_src_overwritten)
    if (vka_acct_on()) vka_gp_part_end(g_cb);   // PEANUTS(plus): DM_VK_ACCT: the part's last step and its queries end in its own command buffer
    // With the encoder the part's end, its submit and the next part's reset and begin are made on its thread, in order with the calls before: the replay thread goes on
    // With encoder lanes the next part is recorded by the next lane: its begin goes into that lane's ring, ahead of its commands
    if (vka_enc_call(part_submit, &pe, sizeof pe)) { if (nl > 1) { vka_enc_switch_lane(next); vka_enc_call(part_begin, &pb, sizeof pb); } else { vka_enc_call(part_begin, &pb, sizeof pb); vka_enc_switch(next); } }
    else { part_submit(&pe); part_begin(&pb); }
    vka_qtrace(QT_PART, S.serial, g_cur_fence, 0, part, 0, 0, 0, NULL);
    g_cb = next; vka_gbar_cb(g_cb);
    vka_draw_cb_switch(g_cb); vka_gp_part(g_cb);
    g_chunk_d0 = g_stat_draws; g_chunk_t0 = now_ns(); g_n_chunks++;
}
// PEANUTS: DM_VK_CHUNK_PASS's default, on its own line to change after a wider comparison: 150 since 2026-11-21 (was 600), measured only on Breath of the Wild with
// Turnip (see DM_VK_CHUNK above). Each in-pass split ends the pass and opens it again with loadOp LOAD, a store and a load of its targets on a tiler, in every game
#define VKA_CHUNK_PASS_DEFAULT 150   // PEANUTS: DM_VK_CHUNK_PASS default
// DM_VK_CHUNK_PASS=n (live; default VKA_CHUNK_PASS_DEFAULT, 0 = off): a pass that has had n draws in the part in progress is also ended there and the part submitted; the next draw opens it again over the
// same targets (loadOp LOAD, after the pass end's barrier), so its contents and the draws' order are kept. A pass of 1,700 draws whose GPU work (14-18 ms) only began after
// all of it was recorded then starts on the GPU while the rest is recorded. Donkey Kong Bananza's level (Adreno 840, DM_VK_GPUPROF): the extra splits cost no measurable GPU
// time (20.2-20.5 ms a frame with them, 20.8-21.0 without); with the GPU clock floor the GPU finished 6-10 ms after recording instead of 10-33
// DM_VK_CHUNK_US=us (live: the next submission; default 1000, 0 = off): a part is also ended at a pass boundary once it has been recorded that long (vka_chunk.h: the frame's
// tail of few-draw, GPU-heavy passes reaches the GPU while the rest is recorded, not at the commit)
static uint64_t part_ns(void) { return now_ns() - g_chunk_t0; }
void vka_exec_cuts(uint64_t c[VKC_N]) { for (int i = 0; i < VKC_N; i++) c[i] = g_n_cut[i]; }   // parts ended so far, by why (the pace line; replay thread)
static inline void chunk_check(void) {
    int gs = vka_gp_split();   // DM_VK_GPUPROF_SPLIT (vka_gprof.c): in the profiled frame a pass ends after every gs draws and opens again at the next one, with no new part
    if (gs > 0 && g_cb) {   // nd: draws in the open pass; ob: the draw about to come opens a pass (none open over its targets, or this split ended it)
        static uint64_t rp; static uint32_t nd; static int ob;
        if (vka_rp_open_for(&S.rt, S.has_rt)) {
            if (vka_n_rp != rp) { rp = vka_n_rp; nd = (uint32_t)ob; }   // a pass a draw opened holds that draw; one a clear opened holds none yet
            if (nd >= (uint32_t)gs) { vka_rp_end(); ob = 1; } else { nd++; ob = 0; }
        } else ob = 1;
    }
    // No part left for the rules (vka_chunk.h VKC_GATE_KEEP): the rest of the submission stays in its last part and its passes stay open (rendering.md "A render pass for
    // every draw past 32 parts")
    if (!g_cb || g_nx >= NCHUNK - VKC_GATE_KEEP) return;
    // DM_VK_CHUNK_US_FIRST=us (live: the next submission; default 300, 0 = DM_VK_CHUNK_US's): the first part of a submission is cut sooner, so the GPU starts the frame
    // sooner: a frame whose GPU work is longer than its recording ends its start time plus its GPU time later (Breath of the Wild handheld on Qualcomm's driver: GPU start
    // 2.3 ms after the recording's, GPU busy 14.9, span 17.8; the game waits for each frame's fence before the next, so the span is the frame)
    int us = g_nx == 0 && g_chunk_us_first > 0 && g_chunk_us > 0 && g_chunk_us_first < g_chunk_us ? g_chunk_us_first : g_chunk_us;
    // PEANUTS: DM_VK_CHUNK_PASS_BUSY=1 (live; default vk_opt pass_split_busy, off without it): no split inside a pass while an earlier submission is still on the GPU: the part would wait behind it anyway, and the
    // split costs the pass a store, a load and (on a tiler) another binning pass of its targets. Ocarina of Time on the AYN Thor (Turnip T30) is GPU-bound (busy 93-97 % of
    // the frame) with 4.4 such splits a frame of its 960x540 scene pass
    int gbusy = VKA_ENV("DM_VK_CHUNK_PASS_BUSY", vka_opt(VKA_OPT_PASS_SPLIT_BUSY)) && g_cur_fence > 1 && vka_done() + 1 < g_cur_fence;
    vkc_cfg c = {g_chunk_draws, us, gbusy ? 0 : VKA_ENV("DM_VK_CHUNK_PASS", VKA_CHUNK_PASS_DEFAULT), NCHUNK - g_nx};   // PEANUTS: the default above
    uint64_t in = g_stat_draws - g_chunk_d0;
    int boundary = vka_rp_split_ok(&S.rt, S.has_rt), inp = 0; uint64_t area = 0;
    if (!boundary && c.pass > 0 && in >= (uint64_t)c.pass && (inp = vka_rp_open_for(&S.rt, S.has_rt))) { uint32_t w = 0, h = 0; vka_rp_depth(&w, &h); area = (uint64_t)w * h; }
    int why = vkc_due(&c, in, boundary, inp, area, part_ns);
    if (why == VKC_NONE) return;
    if (why == VKC_PASS && VKA_ENV("DM_VK_PARTLOG", 0)) { uint32_t w = 0, h = 0; int dep = vka_rp_depth(&w, &h); VLOG("part split inside a pass of %ux%u%s", w, h, dep ? " with depth" : ""); }
    g_n_cut[why]++;
    vka_rp_end(); chunk();
}
static uint64_t g_cur_fence;   // the fence of the submission being replayed, reserved before it (vka_worker.c); 0 = reserved at its commit
// ---------- End markers ----------
// The completion thread (vka_dev.c completion_main) learnt of a submission's end only through its timeline value, which the driver's fence brings: on Turnip on KGSL (T30,
// with the host signalling the timelines) the completion was seen 8.1 ms (p50) after the GPU's end, measured on the parts' hand-over clock (pace line "completion seen after
// GPU end"; Breath of the Wild on the AYN Thor, 2026-11-17: GPU done 15.4 ms after the recording began, completion seen at 24.2), and the game's fence waits, the frame
// step and the frame's span waited for that. Each commit that signals a value now ends with a bottom-of-pipe timestamp into a query of its own (g_eqp, one per value mod
// EMN, reset on the host before the commit), recorded after the commit's barrier to the host (every write of the submission made available) and after its last command;
// the completion thread looks at those queries between short waits for the timeline and takes a written one as the end of that value and of every lower one (the queue
// runs them in order). The timeline and the slots' fences stay as they were for everything else (the present, the GPU's waits). Needs hostQueryReset; without it, or when
// the marker's query may still be in use (its value EMN back not done), the commit has no marker.
// DM_VK_DONE_EARLY=1 (live; default 0 since 0.1.3-plus6): on. It did not shorten the span on the Thor with Turnip T30 (403 of 600 completions seen from the marker,
// "completion seen after GPU end" still 7.8-8.1 ms: the GPU really was still working, see rendering.md), and with Qualcomm's driver v863.1 the device was lost at the
// first submission that carried a marker (a 1-draw submission: "fence 1 not reached", vkWaitSemaphores -3); the cause there is not known. Nothing is made or recorded
// for it while it is off
enum { EMN = 64 };
static VkQueryPool g_eqp; static int g_eqp_ok = -1; static PFN_vkResetQueryPool g_qreset;
static struct { _Atomic uint64_t fence; } g_em[EMN];
int vka_exec_early_on(void) { return g_eqp_ok == 1 && VKA_ENV("DM_VK_DONE_EARLY", 0) != 0; }
static void em_record(VkCommandBuffer cb, uint64_t v) {
    if (!VKA_ENV("DM_VK_DONE_EARLY", 0)) return;
    if (g_eqp_ok < 0) {
        g_eqp_ok = 0;
        g_qreset = V.host_qreset ? (PFN_vkResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkResetQueryPool") : NULL;
        VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = EMN};
        if (g_qreset && ts_init() && !qf.create(V.dev, &ci, NULL, &g_eqp)) { g_qreset(V.dev, g_eqp, 0, EMN); g_eqp_ok = 1; }
        VLOG("completion: %s", g_eqp_ok ? "each submission's end marker is watched besides its timeline value (DM_VK_DONE_EARLY=0: the timeline only)" : "the timeline only (no host query reset or no query pool)");
    }
    if (g_eqp_ok != 1) return;
    unsigned i = (unsigned)(v % EMN); uint64_t old = atomic_load(&g_em[i].fence);
    if (old && vka_done() < old) return;   // (its query may still be pending)
    atomic_store(&g_em[i].fence, 0);
    g_qreset(V.dev, g_eqp, i, 1);
    qf.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_eqp, i);
    atomic_store_explicit(&g_em[i].fence, v, memory_order_release);
}
// The highest value from want to sub whose end marker the GPU has written (0: none yet): every value up to it is done
uint64_t vka_exec_seen(uint64_t want, uint64_t sub) {
    if (g_eqp_ok != 1) return 0;
    uint64_t best = 0;
    for (uint64_t f = want; f <= sub && f < want + EMN; f++) {
        unsigned i = (unsigned)(f % EMN); if (atomic_load_explicit(&g_em[i].fence, memory_order_acquire) != f) continue;
        uint64_t t = 0; if (!qf.get(V.dev, g_eqp, i, 1, 8, &t, 8, VK_QUERY_RESULT_64_BIT) && atomic_load(&g_em[i].fence) == f) best = f;
    }
    return best;
}
// ---------- Start probe ----------
// DM_VK_START_PROBE=1 (live; default 0; needs hostQueryReset): when does the GPU really start and end a submission, on the host's clock, on a driver with no calibrated
// timestamps? The parts' hand-over clock (g_gj) assumes some part finds the GPU idle; on Turnip T30 it put the completion 8 ms after the GPU's end on every setting
// (concurrent binning off, sysmem, a smaller scene), while Qualcomm's driver showed 0.8 ms. Each probed submission gets two timestamps of its own, in a pool reset on
// the host (so a result from an earlier use cannot be read as this one's): at the top of its first part and after its last command. A thread watches for each to be
// written (every 50 us) and notes when; with their values it tells apart: the GPU starting the submission late after its hand-over (start seen late, the two seen
// apart about as far as their values say), the end's write seen late (seen apart much further than the values say), and the completion coming late after the end
// was seen. One line every 120 submissions ("start probe: …")
uint64_t vka_floor_span_of(uint64_t f);   // vka_dev.c
enum { PRN = 16 };
static VkQueryPool g_pp; static int g_pp_ok = -1;
static struct { _Atomic uint64_t seq; uint64_t frame; unsigned slot; _Atomic int ended; } g_pr[PRN];   // seq 0: free; ended: the end timestamp is recorded
static _Atomic uint64_t g_pr_seq; static uint64_t g_pr_cur;   // the probe of the submission being recorded (0: none)
static pthread_mutex_t g_prmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_prcv = PTHREAD_COND_INITIALIZER;
static int cmp_d(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void *probe_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-probe"); vka_fp_host("vk-probe");
    enum { N = 120 }; static double a[N], b[N], c[N], d[N]; int n = 0; uint64_t next = 1;
    for (;;) {
        pthread_mutex_lock(&g_prmu); while (atomic_load(&g_pr_seq) < next) pthread_cond_wait(&g_prcv, &g_prmu); pthread_mutex_unlock(&g_prmu);
        uint64_t last = atomic_load(&g_pr_seq); if (last >= next + PRN) next = last - PRN + 1;   // (fell behind: the newest ones)
        unsigned i = (unsigned)(next % PRN); uint64_t me = next++;
        if (atomic_load(&g_pr[i].seq) != me) continue;
        unsigned slot = g_pr[i].slot; uint64_t f = g_pr[i].frame, t[2] = {0, 0}, seen[2] = {0, 0}, t0 = now_ns();
        for (int q = 0; q < 2; q++) {
            while (now_ns() - t0 < 200000000ull) {
                if (atomic_load(&g_pr[i].seq) != me) goto skip;
                if ((q == 0 || atomic_load(&g_pr[i].ended)) && !qf.get(V.dev, g_pp, i * 2 + (unsigned)q, 1, 8, &t[q], 8, VK_QUERY_RESULT_64_BIT)) { seen[q] = now_ns(); break; }
                struct timespec ts = {0, 50000}; nanosleep(&ts, NULL);
            }
            if (!seen[q]) goto skip;
        }
        uint64_t h = g_part_cpu[slot][0];   // part 1's hand-over (written before the GPU could start it)
        double comp = -1;
        for (uint64_t w0 = now_ns(); now_ns() - w0 < 100000000ull;) {   // the frame's completion as the replay saw it (vka_floor_span)
            uint64_t sp = vka_floor_span_of(f), st = vka_frame_start_ns(f);
            if (sp && st && st + sp >= seen[1] - 2000000ull) { comp = ((double)(st + sp) - (double)seen[1]) / 1e6; break; }
            struct timespec ts = {0, 200000}; nanosleep(&ts, NULL);
        }
        a[n] = h && seen[0] > h ? (seen[0] - h) / 1e6 : 0; b[n] = (seen[1] - seen[0]) / 1e6; c[n] = t[1] > t[0] ? (t[1] - t[0]) * g_ts_ns / 1e6 : 0; d[n] = comp; n++;
        if (n == N) {
            qsort(a, N, sizeof *a, cmp_d); qsort(b, N, sizeof *b, cmp_d); qsort(c, N, sizeof *c, cmp_d); qsort(d, N, sizeof *d, cmp_d);
            VLOG("start probe (DM_VK_START_PROBE, %d submissions, p10/p50/p90 ms): part 1 seen running after its hand-over %.1f/%.1f/%.1f; first to last timestamp by their values %.1f/%.1f/%.1f, seen apart %.1f/%.1f/%.1f; "
                 "completion after the end was seen %.1f/%.1f/%.1f", N, a[N / 10], a[N / 2], a[N * 9 / 10], c[N / 10], c[N / 2], c[N * 9 / 10], b[N / 10], b[N / 2], b[N * 9 / 10], d[N / 10], d[N / 2], d[N * 9 / 10]);
            n = 0;
        }
        continue;
    skip:;
    }
    return NULL;
}
static int probe_on(void) {
    if (!VKA_ENV("DM_VK_START_PROBE", 0)) return 0;
    if (g_pp_ok < 0) {
        g_pp_ok = 0;
        if (!g_qreset && V.host_qreset) g_qreset = (PFN_vkResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkResetQueryPool");
        VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 * PRN};
        pthread_t th;
        if (g_qreset && ts_init() && !qf.create(V.dev, &ci, NULL, &g_pp) && !pthread_create(&th, NULL, probe_main, NULL)) { pthread_detach(th); g_pp_ok = 1; }
        VLOG("start probe: %s", g_pp_ok ? "on" : "not available (no host query reset or no query pool)");
    }
    return g_pp_ok == 1;
}
// At a submission's start, after part 1's top timestamp (slot k, the frame it is for): its probe's start timestamp
static void probe_begin(VkCommandBuffer cb, unsigned k, uint64_t frame) {
    g_pr_cur = 0;
    if (!probe_on()) return;
    uint64_t s = atomic_load(&g_pr_seq) + 1; unsigned i = (unsigned)(s % PRN);
    atomic_store(&g_pr[i].seq, 0); g_qreset(V.dev, g_pp, i * 2, 2);   // (an entry PRN back is long done: a slot's reuse waits for its submission, NSLOT < PRN)
    g_pr[i].frame = frame; g_pr[i].slot = k; atomic_store(&g_pr[i].ended, 0);
    qf.write(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_pp, i * 2);
    atomic_store(&g_pr[i].seq, s); g_pr_cur = s;
    pthread_mutex_lock(&g_prmu); atomic_store(&g_pr_seq, s); pthread_cond_signal(&g_prcv); pthread_mutex_unlock(&g_prmu);
}
static void probe_end(VkCommandBuffer cb) {
    uint64_t s = g_pr_cur; g_pr_cur = 0; if (!s || g_pp_ok != 1) return;
    unsigned i = (unsigned)(s % PRN); if (atomic_load(&g_pr[i].seq) != s) return;
    qf.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_pp, i * 2 + 1); atomic_store(&g_pr[i].ended, 1);
}
// Commits without a signal (vka_qsched.h qs_commit: a part cut at a wait, or a submission replayed while a lower fence is parked): their completion effects wait here, in
// the order they were recorded, and go with the first signal that covers their fence, so they land only after their GPU work
typedef struct { uint64_t fence; pop *ops; int n; } carry_t;
enum { NCARRY = 64 };
static carry_t g_carry[NCARRY]; static int g_ncarry;
static pop *carry_take(uint64_t fence, uint64_t signal, pop *ops, int *n) {
    if (!signal) {
        // A counter report's segment timestamp (kind 2, v: its query in the slot's range, q0: the slot's use) is read when the effects run, which can be after the slot is
        // reused (it waits for its own fence, not the timeline): sh_save keeps the slot's results at its reuse. (Before 2026-11-12 such a report took the completion time, the
        // same for every report carried to one signal: a game reading the GPU time between two of them read 0 ms, Ocarina of Time's dynamic resolution with the GPU waits on)
        if (g_ncarry < NCARRY) { g_carry[g_ncarry++] = (carry_t){fence, ops, *n}; *n = 0; return NULL; }
        VRED_ONCE("completion effects of more than %d unsignalled commits: dropped (events and counter reports not written)", NCARRY);   // (vka_qsched.h keeps it to QS_DEFER_MAX)
        free(ops); *n = 0; return NULL;
    }
    int tot = *n, k = 0;
    for (int i = 0; i < g_ncarry; i++) if (g_carry[i].fence <= signal) tot += g_carry[i].n;
    if (tot == *n) return ops;
    pop *all = malloc((size_t)tot * sizeof *all); int m = 0;
    for (int i = 0; i < g_ncarry; i++) {
        if (g_carry[i].fence <= signal) { if (g_carry[i].n) memcpy(all + m, g_carry[i].ops, (size_t)g_carry[i].n * sizeof *all); m += g_carry[i].n; free(g_carry[i].ops); }
        else g_carry[k++] = g_carry[i];
    }
    g_ncarry = k;
    if (*n) memcpy(all + m, ops, (size_t)*n * sizeof *all);
    free(ops); *n = tot; return all;
}
static uint64_t sub_commit(uint64_t reserved, int has_sig, uint64_t signal);
uint64_t vka_rp_sub_commit(uint64_t reserved) { uint64_t t0 = now_ns(), f = sub_commit(reserved, 0, 0); g_t_commit += now_ns() - t0; return f; }
// The worker's commit with qs_commit's timeline value (0: no signal: its effects wait for the commit that signals past its fence)
uint64_t vka_rp_sub_commit_sig(uint64_t reserved, uint64_t signal) { uint64_t t0 = now_ns(), f = sub_commit(reserved, 1, signal); g_t_commit += now_ns() - t0; return f; }
static uint64_t sub_commit(uint64_t reserved, int has_sig, uint64_t signal) {
    uint64_t fence = reserved ? reserved : vka_fence_next(); g_cur_fence = 0;
    {   // (diagnostic) g_post and g_carry have no lock: one thread commits
        static _Atomic(void *) tp; void *me = __builtin_thread_pointer(), *was = NULL;
        if (!atomic_compare_exchange_strong(&tp, &was, me) && was != me) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("submission commit on another thread than the first (fence %llu, signal %llu)", (unsigned long long)fence, (unsigned long long)signal); atomic_store(&tp, me); }
    }
    if (!has_sig) signal = fence;
    if (g_rc_rec) { g_rc_subf[g_n_sub % 64].sub = g_n_sub; g_rc_subf[g_n_sub % 64].fence = fence; g_rc_rec = 0; }   // (rc_sub_done)
    vka_draw_peek_commit(fence);   // DM_VK_SB_PEEK: this submission's storage buffers, read again once it has completed
    int tail = 0;   // counted for the tail floor (DM_VK_GPU_FLOOR_AUTO=2): given back by the span op when it completes
    if (g_cb && g_stat_draws > g_sub_draws0) { int vka_floor_tail_add(void); tail = vka_floor_tail_add(); post((pop){3, 0, (uint32_t)tail, 0, g_job_frame_set ? g_job_frame : g_frame}); }   // the frame's span at the end of this submission with draws (post_run)
    pop *ops = g_npost ? malloc((size_t)g_npost * sizeof *ops) : NULL; if (ops) memcpy(ops, g_post, (size_t)g_npost * sizeof *ops);
    int n = g_npost; g_npost = 0;
    ops = carry_take(fence, signal, ops, &n);
    if (!g_cb) { if (signal) vka_fence_cpu(signal, ops, n, post_run); else free(ops); return fence; }
    vka_rp_end();
    vka_ub_flush();   // PEANUTS: flush outside-pass deferred inline uniform updates before submission end
    if (VKA_ENV("DM_VK_PARTLOG", 0) && g_nx) { char zb[400]; vka_rp_zstats(zb, sizeof zb); VLOG("last part of the submission of frame %llu: %llu draws%s", (unsigned long long)g_frame, (unsigned long long)(g_stat_draws - g_chunk_d0), zb); }
    vka_disp_settle(g_cb);   // the submission's last dispatches before the steps below and the next submission's (vka_draw.c "Dispatch order")
    rcg_commit();   // PEANUTS(plus): DM_VK_RC_GPU: this submission's query results for the conditions of later ones
    vka_rw_point(g_cb, 'e', 0, 0, 0); vka_rw_commit(fence);   // DM_VK_RANGE_WATCH: the bytes at the submission's end, logged once it is done
    vka_tex_writeback(g_cb);   // PEANUTS: GPU texture writes made visible in guest storage before the host barrier
    vka_tex_pfb_commit(g_cb, fence);   // the texture IDs its shaders read through the pool: copied out for the host (the barrier below) and cleared
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT};
    vk.vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    uint64_t tc0 = now_ns();
    vka_enc_stop();   // every call made: the command buffer is complete
    g_t_cm_enc += now_ns() - tc0;
    unsigned k = (g_slot_i - 1) % NSLOT;
    if (g_slot_ts[k]) qf.write(g_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, k * QPS + 2 * (g_slot_parts[k] - 1) + 1);
    vka_gp_commit(g_cb, fence);
    if (signal) em_record(g_cb, signal);
    probe_end(g_cb);   // DM_VK_START_PROBE   // the GPU's end marker: the completion thread's early sight of this submission's end
    VkResult r = vk.vkEndCommandBuffer(g_cb);
    g_rec_ns += now_ns() - g_sub_t0;
    g_hrec[fence % NHREC] = (typeof(g_hrec[0])){fence, g_frame, S.serial, g_stat_draws - g_sub_draws0, g_stat_ops - g_sub_ops0, g_stat_skipped - g_sub_skip0, now_ns() - g_sub_t0, 0};
    vka_tex_gw_commit(fence);
    vka_floor_commit(tail);
    tc0 = now_ns();
    vka_up_flush(); vka_up_throttle();   // before the submission that may use what it made
    uint64_t tc1 = now_ns(); g_t_cm_up += tc1 - tc0;
    unsigned ks = (g_slot_i - 1) % NSLOT;
    if (!signal && !g_slot[ks].vf) { VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; if (vk.vkCreateFence(V.dev, &fi, NULL, &g_slot[ks].vf)) g_slot[ks].vf = VK_NULL_HANDLE; }
    if (g_slot_ts[ks] && g_slot_parts[ks] >= 1 && g_slot_parts[ks] <= NCHUNK + 1) g_part_cpu[ks][g_slot_parts[ks] - 1] = now_ns();
    if (!r) r = vka_submit_fence(g_cb, signal, !signal ? g_slot[ks].vf : VK_NULL_HANDLE, gate_take());
    if (!r && !signal && g_slot[ks].vf) g_slot[ks].vf_on = 1;   // (no fence made: the slot waits for the timeline, as a signalled one)
    g_t_cm_sub += now_ns() - tc1;
    g_hrec[fence % NHREC].sub_ns = now_ns();
    if (g_stat_draws > g_sub_draws0) frec_note(g_job_frame_set ? g_job_frame : g_frame);
    g_slot[(g_slot_i - 1) % NSLOT].fence = fence;
    if (vka_nan_on() || vka_texstats_on()) vka_nan_commit(fence);
    vka_scratch_retire(fence);
    vka_memu_retire(fence);   // (mesh draws through compute: the submission's arena)
    if (r) {
        static _Atomic int nred; if (atomic_fetch_add(&nred, 1) < 8) VRED("submission %llu: %d (its effects run without the GPU)", (unsigned long long)fence, r);
        vka_qtrace(QT_SUBMIT_ERR, S.serial, fence, 0, (uint32_t)r, 0, 0, 0, NULL);
        VkResult sr = VK_SUCCESS;
        if (signal) {
            pthread_mutex_lock(&V.qmu);   // signalled by the host: later submissions may wait for it
            sr = vka_hung() ? VK_ERROR_DEVICE_LOST : vka_host_signal(V.tl, signal);
            if (!sr && signal > V.tl_queued) __atomic_store_n(&V.tl_queued, signal, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&V.qmu);
        }
        if (sr) { vka_fence_cpu(signal, ops, n, post_run); g_cb = VK_NULL_HANDLE; return fence; }
    }
    if (signal) vka_fence_post(signal, ops, n, post_run);
    if (atomic_load_explicit(&g_synclog, memory_order_relaxed) > 0)
        VLOG("sync sub: frame %llu fence %llu: %llu draws, %d parts, recorded %.2f-%.2f ms, queued", (unsigned long long)g_frame, (unsigned long long)fence,
             (unsigned long long)(g_stat_draws - g_sub_draws0), g_nx + 1, (g_sub_t0 % 1000000000000ull) / 1e6, ms_now());
    g_cb = VK_NULL_HANDLE;
    return fence;
}
uint64_t mtl_last_fence(void) { return vka_fence_last(); }
// DM_VK_SYNCLOG=n (live): the next n of the game's blocking waits (the fence against the last reserved and the last queued, when the wait began and ended), and each
// submission's recording and queueing times (vka_rp_sub_commit), on one clock (ms): where a frame's wait goes. The count starts again when the value changes
static int synclog(void) { static int last; int v = VKA_ENV("DM_VK_SYNCLOG", 0); if (v != last) { last = v; atomic_store(&g_synclog, v); } return atomic_load(&g_synclog) > 0; }
int mtl_wait(uint64_t fence, uint64_t timeout_ns) {
    if (timeout_ns && vka_done() < fence && synclog()) {
        double t0 = ms_now(); int r = vka_wait_done(fence, timeout_ns);
        if (atomic_fetch_sub(&g_synclog, 1) > 0) VLOG("sync wait: frame %llu fence %llu (last reserved %llu, queued %llu, done %s): %.2f-%.2f ms, %.2f ms", (unsigned long long)g_frame, (unsigned long long)fence,
                                                (unsigned long long)vka_fence_last(), (unsigned long long)vka_fence_queued(), r ? "yes" : "timeout", t0, ms_now(), ms_now() - t0);
        return r;
    }
    return vka_wait_done(fence, timeout_ns);
}
int mtl_wait_acq(uint64_t fence, uint64_t timeout_ns) { return vka_wait_done(fence, timeout_ns); }
void mtl_finish(void) { vka_wait_done(vka_fence_last(), UINT64_MAX); }
void mtl_present_flush(void);
void vka_pso_pause(int on);
void mtl_drain(void) { vka_pso_pause(1); vka_pso_save(1); mtl_present_flush(); mtl_finish(); if (vka_ok()) vka_queue_idle(); }

// ---------- Buffers ----------
static void buf_copy(uint64_t src, uint64_t dst, uint64_t n) {
    vka_tex_gw_copy(src, dst, n);
    while (n) {
        VkBuffer sb, db; VkDeviceSize so, dof;
        uint64_t a = vka_gpu_addr_run(src, n, &sb, &so), b = vka_gpu_addr_run(dst, n, &db, &dof), k = a < b ? a : b;   // PEANUTS: resolve virtual pool buffers
        if (!k) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8) VRED("buffer copy %#llx → %#llx (%llu bytes): %s is not in placed guest RAM", (unsigned long long)src, (unsigned long long)dst, (unsigned long long)n, a ? "the destination" : "the source"); return; }
        VkBufferCopy c = {so, dof, k}; vk.vkCmdCopyBuffer(g_cb, sb, db, 1, &c);
        src += k; dst += k; n -= k;
    }
}
static void buf_fill(uint64_t dst, uint64_t n, uint32_t value) {
    vka_tex_gw_fill(dst, n, value);
    if ((dst | n) & 3) { VRED_ONCE("buffer fill at %#llx of %llu bytes is not 4-byte aligned", (unsigned long long)dst, (unsigned long long)n); return; }
    while (n) {
        VkBuffer b; VkDeviceSize o; uint64_t k = vka_gpu_addr_run(dst, n, &b, &o);   // PEANUTS: resolve virtual pool buffers
        if (!k) { VRED_ONCE("buffer fill at %#llx is not in placed guest RAM", (unsigned long long)dst); return; }
        vk.vkCmdFillBuffer(g_cb, b, o, k & ~3ull, value); dst += k; n -= k;
    }
}
static void buf_update(const void *data, uint64_t dst, uint64_t n) {   // inline data, in GPU order: through scratch memory
    vka_tex_gw_update(dst, n, data);
    vka_span s; if (!n || !vka_scratch(n, 16, &s)) return;
    memcpy(s.ptr, data, n);
    for (uint64_t done = 0; done < n;) {
        VkBuffer b; VkDeviceSize o; uint64_t k = vka_gpu_addr_run(dst + done, n - done, &b, &o);   // PEANUTS: resolve virtual pool buffers
        if (!k) { VRED_ONCE("inline buffer update at %#llx is not in placed guest RAM", (unsigned long long)(dst + done)); return; }
        VkBufferCopy c = {s.off + done, o, k}; vk.vkCmdCopyBuffer(g_cb, s.buf, b, 1, &c); done += k;
    }
}

// ---------- Clears ----------
static float srgb_enc(float c) { c = c < 0 ? 0 : c > 1 ? 1 : c; return c <= 0.0031308f ? 12.92f * c : 1.055f * powf(c, 1 / 2.4f) - 0.055f; }
// PEANUTS begin: the channels a colour format has as a clear mask so a mask that covers them all is a whole clear
static uint32_t fmt_chan_mask(VkFormat v) {
    switch (v) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB:
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT: return 0x1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_SRGB:
    case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT: return 0x3;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: return 0x7;
    default: return 0xf;
    }
}
// PEANUTS end
static VkClearColorValue color_value(const vka_fmt *f, const float rgba[4]) {
    VkClearColorValue v;
    for (int i = 0; i < 4; i++) {
        if (f->kind == 1) v.uint32[i] = (uint32_t)rgba[i];
        else if (f->kind == 2) v.int32[i] = (int32_t)rgba[i];
        else v.float32[i] = f->srgb && i < 3 ? srgb_enc(rgba[i]) : rgba[i];
    }
    return v;
}
static void level_size(const vka_img *im, uint32_t lv, uint32_t *w, uint32_t *h) { *w = im->w >> lv ? im->w >> lv : 1; *h = im->h >> lv ? im->h >> lv : 1; }
static void rt_range(const vka_img *im, const view_t *v, int has_v, uint32_t *lv, uint32_t *l0, uint32_t *nl) {
    *lv = has_v && v->set_levels ? v->base_level : 0;
    *l0 = has_v && v->set_layers ? v->min_layer : 0;
    if (!vka_img_lv(im, lv)) { *lv = im->levels; *nl = 0; return; }   // a level the image leaves out (a sparse texture's unmapped levels)
    uint32_t all = vka_img_slices(im, *lv);
    *nl = has_v && v->set_layers && v->nlayers ? v->nlayers : all - (*l0 < all ? *l0 : 0);
    if (*l0 + *nl > all) *nl = *l0 < all ? all - *l0 : 0;
}
// A clear of part of a level: one dynamic-rendering pass over the attachment, vkCmdClearAttachments in the rectangle
static void clear_rect(vka_img *im, VkFormat fmt, VkImageAspectFlags asp, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rc, const VkClearValue *val) {
    int color = asp == VK_IMAGE_ASPECT_COLOR_BIT;
    if (!(im->usage & (color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) {
        VRED_ONCE("partial clear of a texture that cannot be an attachment (serial %llu format %#x)", (unsigned long long)im->serial, im->d.format); return; }
    VkImageView view = vka_view(im, fmt, nl > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, im->aspect, lv, 1, l0, nl, NULL);
    if (!view) return;
    uint32_t w, h; level_size(im, lv, &w, &h);
    VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = nl, .colorAttachmentCount = color, .pColorAttachments = color ? &a : NULL,
                          .pDepthAttachment = im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? &a : NULL, .pStencilAttachment = im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? &a : NULL};
    vk.vkCmdBeginRendering(g_cb, &ri);
    VkClearAttachment ca = {asp, 0, *val}; VkClearRect cr = {rc, 0, nl};
    vk.vkCmdClearAttachments(g_cb, 1, &ca, 1, &cr);
    vk.vkCmdEndRendering(g_cb);
}
static int scissored(const vka_img *im, uint32_t lv, VkRect2D *rc) {   // 1 = the scissor leaves part of the level out; rc = what is left (may be empty)
    uint32_t w, h; level_size(im, lv, &w, &h);
    *rc = (VkRect2D){{0, 0}, {w, h}};
    if (!S.has_sc) return 0;
    int64_t x0 = S.sc.x > 0 ? S.sc.x : 0, y0 = S.sc.y > 0 ? S.sc.y : 0, x1 = (int64_t)S.sc.x + S.sc.w, y1 = (int64_t)S.sc.y + S.sc.h;
    if (im->rsc) { vkrs_span(&x0, &x1, vka_rs_q); vkrs_span(&y0, &y1, vka_rs_q); }   // PEANUTS: the scissor in a scaled target's pixels (DM_RES_SCALE), as the draws' is (vka_draw.c rs_sc)
    if (x1 > w) x1 = w; if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) { rc->extent = (VkExtent2D){0, 0}; return 1; }
    *rc = (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
    return !(x0 == 0 && y0 == 0 && x1 == w && y1 == h);
}
// Clears of the bound targets go into the render pass over them (vka_rp_clear): the title's 63 draws took 59 passes when each clear and rebinding ended the pass. Outside a
// pass otherwise (vka_clear_outside); DM_VK_PASS_CLEARS=0 keeps them all outside
static int clear_in_pass(const vka_pclear *c) {
    int on = VKA_ENV("DM_VK_PASS_CLEARS", 1);
    if (on && vka_rp_clear(&S.rt, S.has_rt, &S.d, c)) { g_n_pclear++; return 1; }
    vka_rp_end();
    return 0;
}
void vka_clear_outside(const vka_pclear *c) {
    vka_rp_discard_forget();   // PEANUTS: a clear outside a pass writes its texture: no discard stands (vka_draw.c vka_rp_discard)
    vka_img *im = c->im; VkClearValue val = c->out;
    // PEANUTS begin: a colour clear through a colour view of a D16 or D32F texture is a depth clear to the red value
    if (c->ci >= 0 && im->f.kind == 3 && (im->f.vk == VK_FORMAT_D16_UNORM || im->f.vk == VK_FORMAT_D32_SFLOAT)) {
        float d = c->out.color.float32[0]; VkClearValue z; memset(&z, 0, sizeof z); z.depthStencil.depth = d > 0 ? (d < 1 ? d : 1) : 0;
        if (c->whole) { VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_DEPTH_BIT, c->lv, 1, c->l0, c->nl}; vk.vkCmdClearDepthStencilImage(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z.depthStencil, 1, &rg); }
        else clear_rect(im, im->f.vk, VK_IMAGE_ASPECT_DEPTH_BIT, c->lv, c->l0, c->nl, c->rc, &z);
        if (c->whole) vka_barrier_stages(g_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        else vka_barrier_stages(g_cb, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        static _Atomic int nz; if (atomic_fetch_add(&nz, 1) < 4) VLOG("depth texture cleared through a colour view: serial %llu VkFormat %d %ux%u level %u layers %u+%u %s depth %g",
            (unsigned long long)im->serial, im->f.vk, im->w, im->h, c->lv, c->l0, c->nl, c->whole ? "whole" : "part", z.depthStencil.depth);
        return;
    }
    // PEANUTS end
    if (c->ci >= 0) {
        int is3d = im->d.target == NVN_TEXTURE_TARGET_3D, some = is3d && (c->l0 || c->nl < vka_img_slices(im, c->lv));   // some of a 3D texture's slices: through a 2D-array view of them
        if (c->whole && c->fmt == im->f.vk && !some) {
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, c->lv, 1, is3d ? 0 : c->l0, is3d ? 1 : c->nl};
            vk.vkCmdClearColorImage(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &val.color, 1, &rg);
        } else clear_rect(im, c->fmt, VK_IMAGE_ASPECT_COLOR_BIT, c->lv, c->l0, c->nl, c->rc, &val);
    } else {
        if (c->whole) { VkImageSubresourceRange rg = {c->asp, c->lv, 1, c->l0, c->nl}; vk.vkCmdClearDepthStencilImage(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &val.depthStencil, 1, &rg); }
        else clear_rect(im, im->f.vk, c->asp, c->lv, c->l0, c->nl, c->rc, &val);
    }
    // PEANUTS begin: scope clear-outside barrier to transfer or attachment writes
    int whole = c->ci >= 0 ? (c->whole && c->fmt == im->f.vk && !(im->d.target == NVN_TEXTURE_TARGET_3D && (c->l0 || c->nl < vka_img_slices(im, c->lv)))) : c->whole;
    if (whole) vka_barrier_stages(g_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    else vka_barrier_stages(g_cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    // PEANUTS end
}
static int color_masked(vka_img *im, VkFormat fmt, uint8_t kind, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rc, uint32_t mask, const VkClearColorValue *val);   // PEANUTS
static void clear_color(const p_clear_color *c) {
    vka_rp_prep_clear(&S.rt, S.has_rt);
    if (S.rc_skip) return;
    if (!S.has_rt || c->index < 0 || c->index >= S.rt.n || c->index >= 8 || !S.rt.color[c->index]) { VRED_ONCE("color clear of target %d, which is not bound", c->index); return; }
    if (!c->mask) return;
    if (vka_rs_on() && vka_rp_rs(&S.rt, S.has_rt) < 0) { vka_rs_st.skip++; return; }   // PEANUTS: DM_RES_SCALE: the bound targets at one scale before the clear measures its rectangle (as a pass does)
    const tex_t *t = S.rt.color[c->index]; const view_t *v = &S.rt.cview[c->index]; int hv = S.rt.has_cview[c->index];
    vka_img *im = vka_tex_get(t, g_cb); vka_fmt f;
    if (!im || !vka_fmt_of(hv && v->set_format ? v->format : t->d.format, &f)) return;
    if (f.kind >= 3) { VRED_ONCE("color clear of a depth texture (format %#x)", t->d.format); return; }   // PEANUTS: a channel-masked clear no longer stops here; it is drawn (color_masked)
    vka_tex_own(im, g_cb);   // (zero-shared: memory of its own before the clear, which may also become the next pass's loadOp)
    uint32_t lv, l0, nl; rt_range(im, v, hv, &lv, &l0, &nl);
    if (lv >= im->levels || !nl) return;
    VkRect2D rc; int part = scissored(im, lv, &rc);
    if (!rc.extent.width) return;
    vka_fmt fl = f; fl.srgb = 0;   // in a pass the attachment is the sRGB view: the clear colour stays linear there
    vka_pclear pc = {c->index, im, f.vk, VK_IMAGE_ASPECT_COLOR_BIT, lv, l0, nl, rc, !part, {.color = color_value(&f, c->rgba)}, {.color = color_value(&fl, c->rgba)}};
    if (atomic_load_explicit(&vka_rb_track, memory_order_relaxed) && !im->is_video) vka_rb_color = (uint8_t)(1 + (f.srgb != 0));   // PEANUTS: texture readback: a colour clear counts as a use as a colour target, as a pass does (noted with the write on the next line: vka_readback.inc)
    vka_img_written(im); g_stat_ops++;
    // PEANUTS: a channel-masked clear is drawn outside the pass (color_masked)
    uint32_t has = fmt_chan_mask(f.view);   // PEANUTS: a mask that covers every channel of the format is a whole clear
    if ((c->mask & has) != has) { vka_rp_end(); color_masked(im, f.vk, f.kind, lv, l0, nl, rc, c->mask, &pc.out.color); vka_barrier(g_cb); return; }
    int inpass = clear_in_pass(&pc); if (!inpass) vka_clear_outside(&pc);
    if (g_rcl > 0 && im->d.target == NVN_TEXTURE_TARGET_3D) { g_rcl--; VLOG("rc 3d clear: frame %llu serial %llu %ux%ux%u fmt %#x level %u slices %u+%u of %u, %s, %s, rgba %g %g %g %g", (unsigned long long)g_frame, (unsigned long long)im->serial,
        im->w, im->h, vka_img_slices(im, 0), t->d.format, lv, l0, nl, vka_img_slices(im, lv), part ? "scissored" : "whole", inpass ? "in the pass" : "outside", c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3]); }   // DM_VK_RC_LOG
}
// A stencil clear with a write mask (agl clears single stencil bits it uses as masks): Vulkan's clears write every bit, so it is a draw. A full-viewport triangle (the present's
// rotation vertex shader, no fragment shader) with the stencil test always passing, REPLACE with the reference = the clear value, and the clear's write mask as the dynamic
// write mask; depth untouched. One pipeline per depth-stencil format and sample count
static struct { VkFormat f; uint32_t samples; VkPipeline p; } g_smc[8]; static int g_nsmc; static VkPipelineLayout g_smc_lay; static VkShaderModule g_smc_vs;
static VkPipeline smc_pipeline(const vka_img *im) {
    for (int i = 0; i < g_nsmc; i++) if (g_smc[i].f == im->f.vk && g_smc[i].samples == im->samples) return g_smc[i].p;
    if (g_nsmc == 8) return VK_NULL_HANDLE;
    VkResult r = 0;
    if (!g_smc_lay) {
        VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT, 0, 6 * sizeof(float)};
        VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
        VkShaderModuleCreateInfo mv = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_rot_vert, .pCode = vka_rot_vert};
        if ((r = vk.vkCreatePipelineLayout(V.dev, &li, NULL, &g_smc_lay)) || (r = vk.vkCreateShaderModule(V.dev, &mv, NULL, &g_smc_vs))) { VRED("masked stencil clear: layout / shader %d", r); return VK_NULL_HANDLE; }
    }
    VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = g_smc_vs, .pName = "main"};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = (VkSampleCountFlagBits)im->samples};
    VkStencilOpState so = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xff, 0, 0};
    VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .stencilTestEnable = VK_TRUE, .front = so, .back = so};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[4] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 4, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .depthAttachmentFormat = im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? im->f.vk : VK_FORMAT_UNDEFINED, .stencilAttachmentFormat = im->f.vk};
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = 1, .pStages = &st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &dss, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = g_smc_lay};
    VkPipeline p = VK_NULL_HANDLE;
    if ((r = vk.vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &gi, NULL, &p))) { VRED_ONCE("masked stencil clear pipeline (format %d): %d", im->f.vk, r); return VK_NULL_HANDLE; }
    g_smc[g_nsmc++] = (typeof(g_smc[0])){im->f.vk, im->samples, p};
    return p;
}
static void stencil_masked(vka_img *im, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rc, uint32_t mask, uint32_t value) {
    VkPipeline p = smc_pipeline(im);
    if (!p || !(im->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) { VRED_ONCE("stencil clear with write mask %#x: no pipeline, stencil left", mask); return; }
    uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1;
    for (uint32_t l = l0; l < l0 + nl; l++) {   // a layer at a time: the vertex shader writes no layer
        VkImageView view = vka_view(im, im->f.vk, VK_IMAGE_VIEW_TYPE_2D, im->aspect, lv, 1, l, 1, NULL);
        if (!view) return;
        VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                              .pDepthAttachment = im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? &a : NULL, .pStencilAttachment = &a};
        vk.vkCmdBeginRendering(g_cb, &ri);
        float pc[6] = {0};
        VkViewport v = {0, 0, (float)w, (float)h, 0, 1};
        vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vk.vkCmdPushConstants(g_cb, g_smc_lay, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
        vk.vkCmdSetViewport(g_cb, 0, 1, &v); vk.vkCmdSetScissor(g_cb, 0, 1, &rc);
        vk.vkCmdSetStencilWriteMask(g_cb, VK_STENCIL_FACE_FRONT_AND_BACK, mask); vk.vkCmdSetStencilReference(g_cb, VK_STENCIL_FACE_FRONT_AND_BACK, value);
        vk.vkCmdDraw(g_cb, 3, 1, 0, 0);
        vk.vkCmdEndRendering(g_cb);
    }
    vka_dyn_invalidate();   // its pipeline's static state replaced the draws' dynamic state
}
// PEANUTS begin: channel-masked colour clears
// A colour clear with a channel mask (Persona 5 Royal clears only the alpha of a 1920x1080 RGBA8 texture with ClearTexture mask 0x8 before its battle party HUD, which then draws
// against that alpha): Vulkan's clears write every channel, so it is a draw. A full-viewport triangle (the present's rotation vertex shader) whose fragment shader writes the clear
// value from push constants, the colour write mask = the clear's mask, no blending, over the clear's rectangle. One pipeline per format, sample count, mask and numeric class
static struct { VkFormat f; uint32_t samples, mask; uint8_t kind; VkPipeline p; } g_cmc[16]; static int g_ncmc; static VkPipelineLayout g_cmc_lay; static VkShaderModule g_cmc_vs, g_cmc_fs[3];
static VkPipeline cmc_pipeline(const vka_img *im, VkFormat fmt, uint8_t kind, uint32_t mask) {
    for (int i = 0; i < g_ncmc; i++) if (g_cmc[i].f == fmt && g_cmc[i].samples == im->samples && g_cmc[i].mask == mask && g_cmc[i].kind == kind) return g_cmc[i].p;
    if (g_ncmc == 16 || kind > 2) return VK_NULL_HANDLE;
    VkResult r = 0;
    if (!g_cmc_lay) {
        VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 12 * sizeof(float)};   // rot.vert's m, t; the clear value at 32
        VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
        VkShaderModuleCreateInfo mv = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_rot_vert, .pCode = vka_rot_vert};
        VkShaderModuleCreateInfo mf[3] = {{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_mclr_float_frag, .pCode = vka_mclr_float_frag},
                                          {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_mclr_uint_frag, .pCode = vka_mclr_uint_frag},
                                          {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_mclr_sint_frag, .pCode = vka_mclr_sint_frag}};
        r = vk.vkCreatePipelineLayout(V.dev, &li, NULL, &g_cmc_lay);
        if (!r) r = vk.vkCreateShaderModule(V.dev, &mv, NULL, &g_cmc_vs);
        for (int i = 0; i < 3 && !r; i++) r = vk.vkCreateShaderModule(V.dev, &mf[i], NULL, &g_cmc_fs[i]);
        if (r) { VRED("masked colour clear: layout / shaders %d", r); g_ncmc = 16; return VK_NULL_HANDLE; }
    }
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = g_cmc_vs, .pName = "main"},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = g_cmc_fs[kind], .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = (VkSampleCountFlagBits)im->samples};
    VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = mask};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &dss, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = g_cmc_lay};
    VkPipeline p = VK_NULL_HANDLE;
    if ((r = vk.vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &gi, NULL, &p))) { VRED_ONCE("masked colour clear pipeline (format %d mask %#x): %d", fmt, mask, r); return VK_NULL_HANDLE; }
    g_cmc[g_ncmc++] = (typeof(g_cmc[0])){fmt, im->samples, mask, kind, p};
    return p;
}
// fmt: the view format the clear value is made for (val as color_value made it, sRGB already encoded for a UNORM-stored sRGB format). 0 = not done (logged once)
static int color_masked(vka_img *im, VkFormat fmt, uint8_t kind, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rc, uint32_t mask, const VkClearColorValue *val) {
    mask &= 0xf;
    if (!mask) return 1;
    VkPipeline p = (im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? cmc_pipeline(im, fmt, kind, mask) : VK_NULL_HANDLE;
    if (!p) { VRED_ONCE("colour clear with channel mask %#x (serial %llu format %d): no pipeline or not an attachment: skipped", mask, (unsigned long long)im->serial, fmt); return 0; }
    uint32_t w, h; level_size(im, lv, &w, &h);
    float pc[12] = {0}; memcpy(&pc[8], val, 16);
    VkViewport v = {0, 0, (float)w, (float)h, 0, 1};
    for (uint32_t l = l0; l < l0 + nl; l++) {   // a layer at a time: the vertex shader writes no layer
        VkImageView view = vka_view(im, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, l, 1, NULL);
        if (!view) return 0;
        VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &a};
        vk.vkCmdBeginRendering(g_cb, &ri);
        vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vk.vkCmdPushConstants(g_cb, g_cmc_lay, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
        vk.vkCmdSetViewport(g_cb, 0, 1, &v); vk.vkCmdSetScissor(g_cb, 0, 1, &rc);
        vk.vkCmdDraw(g_cb, 3, 1, 0, 0);
        vk.vkCmdEndRendering(g_cb);
    }
    vka_dyn_invalidate();   // its pipeline replaced the draws' state
    static _Atomic int n; if (!atomic_exchange(&n, 1)) VLOG("colour clear with channel mask %#x drawn: serial %llu %ux%u format %d, rect %d,%d %ux%u", mask, (unsigned long long)im->serial, w, h, fmt,
                                                           rc.offset.x, rc.offset.y, rc.extent.width, rc.extent.height);
    return 1;
}
// PEANUTS end
static void clear_ds(const p_clear_ds *c) {
    vka_rp_prep_clear(&S.rt, S.has_rt);
    if (S.rc_skip || !S.has_rt || !S.rt.depth) return;
    if (vka_rs_on() && vka_rp_rs(&S.rt, S.has_rt) < 0) { vka_rs_st.skip++; return; }   // PEANUTS: DM_RES_SCALE: as clear_color
    vka_img *im = vka_tex_get(S.rt.depth, g_cb);
    if (!im || im->f.kind < 3) return;
    vka_tex_own(im, g_cb);
    VkImageAspectFlags asp = 0; unsigned sm = (unsigned)c->stencil_mask & 0xff;
    if (c->depth_mask && (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
    int masked = sm && sm != 0xff && (im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT);   // drawn (stencil_masked)
    if (sm == 0xff && (im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!asp && !masked) return;
    uint32_t lv, l0, nl; rt_range(im, &S.rt.dview, S.rt.has_dview, &lv, &l0, &nl);
    if (lv >= im->levels || !nl) return;
    VkRect2D rc; int part = scissored(im, lv, &rc);
    if (!rc.extent.width) return;
    VkClearValue val = {.depthStencil = {c->depth, (uint32_t)c->stencil & 0xff}};
    vka_pclear pc = {-1, im, im->f.vk, asp, lv, l0, nl, rc, !part, val, val};
    if (!masked && asp && clear_in_pass(&pc)) { vka_img_written(im); g_stat_ops++; return; }
    vka_rp_end();
    if (masked) { stencil_masked(im, lv, l0, nl, rc, sm, (uint32_t)c->stencil & 0xff); vka_img_written(im); g_stat_ops++; vka_barrier(g_cb); if (!asp) return; }
    vka_clear_outside(&pc);
    vka_img_written(im); g_stat_ops++;
}
static void clear_tex(const p_clear_tex *c) {
    if (S.rc_skip || !c->tex) return;
    vka_img *im = vka_tex_get(c->tex, g_cb); vka_fmt f;
    if (!im || !vka_fmt_of(c->has_view && c->view.set_format ? c->view.format : c->tex->d.format, &f)) return;
    if (f.kind >= 3) { VRED_ONCE("ClearTexture of a depth / stencil texture (format %#x)", c->tex->d.format); return; }
    if (!(c->mask & 0xf)) return;   // PEANUTS: a partial mask is drawn below (color_masked)
    vka_tex_own(im, g_cb);
    uint32_t lv = c->has_view && c->view.set_levels ? c->view.base_level : 0, l0 = (c->has_view && c->view.set_layers ? c->view.min_layer : 0) + (uint32_t)c->r.zoffset, nl = c->r.depth > 0 ? (uint32_t)c->r.depth : 1;
    if (!vka_img_lv(im, &lv)) return;
    uint32_t all = vka_img_slices(im, lv); int is3d = im->d.target == NVN_TEXTURE_TARGET_3D;
    if (l0 >= all) return; if (l0 + nl > all) nl = all - l0;
    uint32_t w, h; level_size(im, lv, &w, &h);
    // PEANUTS: DM_RES_SCALE: the region in a scaled image's pixels (vka_resscale.inc); c is the record itself for any other image
    p_clear_tex c_rs; if (im->rsc) { c_rs = *c; if (!vka_rs_rect(im, &c_rs.r.xoffset, &c_rs.r.yoffset, &c_rs.r.width, &c_rs.r.height)) return; c = &c_rs; }
    VkClearValue val;
    if (c->is_uint) for (int i = 0; i < 4; i++) val.color.uint32[i] = c->c.u[i]; else val.color = color_value(&f, c->c.f);
    // PEANUTS begin: channel-masked ClearTexture
    uint32_t has = fmt_chan_mask(f.view);   // PEANUTS: a mask that covers every channel of the format is a whole clear
    if ((c->mask & has) != has) {
        if (is3d) { VRED_ONCE("ClearTexture with channel mask %#x of a 3D texture is not on Vulkan yet: skipped", c->mask); return; }
        vka_rp_end();
        int32_t x0 = c->r.xoffset > 0 ? c->r.xoffset : 0, y0 = c->r.yoffset > 0 ? c->r.yoffset : 0;
        int64_t x1 = (int64_t)c->r.xoffset + c->r.width, y1 = (int64_t)c->r.yoffset + c->r.height; if (x1 > w) x1 = w; if (y1 > h) y1 = h;
        if (x1 <= x0 || y1 <= y0) return;
        color_masked(im, f.vk, f.kind, lv, l0, nl, (VkRect2D){{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, c->mask, &val.color);
        vka_img_written(im); g_stat_ops++;
        vka_barrier(g_cb);
        return;
    }
    // PEANUTS end
    if (c->r.xoffset == 0 && c->r.yoffset == 0 && (uint32_t)c->r.width >= w && (uint32_t)c->r.height >= h && f.vk == im->f.vk && (!is3d || (!l0 && nl == all))) {
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, is3d ? 0 : l0, is3d ? 1 : nl}; vk.vkCmdClearColorImage(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &val.color, 1, &rg);
    } else clear_rect(im, f.vk, VK_IMAGE_ASPECT_COLOR_BIT, lv, l0, nl, (VkRect2D){{c->r.xoffset, c->r.yoffset}, {(uint32_t)c->r.width, (uint32_t)c->r.height}}, &val);
    if (g_rcl > 0 && is3d) { g_rcl--; VLOG("rc 3d cleartexture: frame %llu serial %llu %ux%ux%u fmt %#x level %u slices %u+%u of %u, rect %d,%d %dx%d, %s, value %08x %08x %08x %08x", (unsigned long long)g_frame, (unsigned long long)im->serial,
        im->w, im->h, vka_img_slices(im, 0), c->tex->d.format, lv, l0, nl, all, c->r.xoffset, c->r.yoffset, c->r.width, c->r.height, f.vk == im->f.vk ? "own format" : "view format", val.color.uint32[0], val.color.uint32[1], val.color.uint32[2], val.color.uint32[3]); }   // DM_VK_RC_LOG
    vka_img_written(im); g_stat_ops++;
    vka_barrier(g_cb);
}

// ---------- Copies ----------
static VkImageAspectFlags copy_aspect(const vka_img *im, const char *what) {
    if (im->f.kind == 0 || im->f.kind == 1 || im->f.kind == 2) return VK_IMAGE_ASPECT_COLOR_BIT;
    if (im->f.vk == VK_FORMAT_D16_UNORM || im->f.vk == VK_FORMAT_D32_SFLOAT) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (im->f.vk == VK_FORMAT_S8_UINT) return VK_IMAGE_ASPECT_STENCIL_BIT;
    VRED_ONCE("%s of a packed depth-stencil texture (format %#x) is not on Vulkan yet: NVN's buffer layout interleaves what Vulkan copies by aspect", what, im->d.format);
    return 0;
}
// Buffer ↔ texture: c->src is the buffer's guest address. Rows are SetCopyRowStride bytes apart (tightly packed without it), layers / slices SetCopyImageStride
static void copy_bt(const p_copy_b2t *c, int to_tex) {
    if (!c->tex) return;
    vka_img *im = to_tex ? vka_tex_get(c->tex, g_cb) : vka_tex_get_src(c->tex, g_cb);   // PEANUTS: a texture → buffer copy reads it (vka_tex_get_src)
    if (!im) return;
    if (to_tex) vka_tex_own(im, g_cb);
    // PEANUTS: DM_RES_SCALE: the buffer's texels are the texture's size, so a scaled image is made 1x first (and its shape stays 1x: vka_resscale.inc)
    if (im->rsc && !vka_tex_rs_down(im, g_cb, to_tex ? RS_WHY_B2T : RS_WHY_T2B)) { vka_rs_st.skip++; VRED_ONCE("res scale: a buffer copy with scaled texture serial %llu was left out (it could not be made 1x then)", (unsigned long long)im->serial); return; }
    VkImageAspectFlags asp = copy_aspect(im, to_tex ? "buffer → texture copy" : "texture → buffer copy"); if (!asp) return;
    if (im->samples > 1) { VRED_ONCE("buffer copy of a multisampled texture"); return; }
    const vka_fmt *f = &im->f;
    unsigned lv = c->has_view && c->view.set_levels ? c->view.base_level : 0, l0 = c->has_view && c->view.set_layers ? c->view.min_layer : 0;
    vka_tex_soft_copy(im, to_tex ? (int)lv : -1, g_cb);   // (a soft texture copied from, or into at level 0: made whole first)
    unsigned lv_game = lv;   // PEANUTS(upstream-candidate): the game's level, for the storage mirror below (vka_img_lv maps it to the image's own)
    if (!vka_img_lv(im, &lv) || c->r.width <= 0 || c->r.height <= 0) return;
    size_t row = S.copy_stride ? (size_t)S.copy_stride : (size_t)((c->r.width + f->bw - 1) / f->bw) * f->bpb, rows = (size_t)(c->r.height + f->bh - 1) / f->bh;
    size_t img = S.copy_img_stride ? (size_t)S.copy_img_stride : row * rows;
    int is3d = im->depth > 1 || c->tex->d.target == NVN_TEXTURE_TARGET_3D, nz = c->r.depth > 0 ? c->r.depth : 1;
    if (row % f->bpb) { VRED_ONCE("buffer copy row stride %zu is not a whole number of %u-byte blocks", row, f->bpb); return; }
    uint64_t span = img * (size_t)(nz - 1) + row * (rows - 1) + (size_t)((c->r.width + f->bw - 1) / f->bw) * f->bpb;
    VkBuffer b; VkDeviceSize o;
    if (!vka_gpu_addr(c->src, span, &b, &o)) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8) VRED("%s at %#llx (%llu bytes) is not in placed guest RAM", to_tex ? "buffer → texture copy source" : "texture → buffer copy destination", (unsigned long long)c->src, (unsigned long long)span); return; }   // PEANUTS: resolve virtual pool buffers
    vka_span s = {0}; VkDeviceSize al = asp == VK_IMAGE_ASPECT_COLOR_BIT ? (f->bpb % 4 == 0 ? f->bpb : f->bpb % 2 == 0 ? 2 * f->bpb : 4 * f->bpb) : 4;   // a whole block and a multiple of 4
    int bounce = o % al != 0 || (img % row) != 0;   // Vulkan wants block-aligned offsets and layers a whole number of rows apart
    if (bounce) {
        size_t wb = (size_t)((c->r.width + f->bw - 1) / f->bw) * f->bpb;
        if (!vka_scratch(wb * rows * (size_t)nz, al * 16, &s)) return;
        if (to_tex) for (int z = 0; z < nz; z++) for (size_t y = 0; y < rows; y++) { VkBufferCopy bc = {o + z * img + y * row, s.off + (z * rows + y) * wb, wb}; vk.vkCmdCopyBuffer(g_cb, b, s.buf, 1, &bc); }
        if (to_tex) vka_barrier(g_cb);
        row = wb; img = wb * rows;
    }
    VkBufferImageCopy rg[64]; int n = 0;
    for (int z = 0; z < (is3d ? 1 : nz) && n < 64; z++)
        rg[n++] = (VkBufferImageCopy){(bounce ? s.off : o) + (is3d ? 0 : z * img), (uint32_t)(row / f->bpb * f->bw), (uint32_t)(img / row * f->bh),
            {asp, lv, is3d ? 0 : l0 + (uint32_t)c->r.zoffset + (uint32_t)z, 1}, {c->r.xoffset, c->r.yoffset, is3d ? c->r.zoffset : 0}, {(uint32_t)c->r.width, (uint32_t)c->r.height, is3d ? (uint32_t)nz : 1}};
    if (to_tex) { vk.vkCmdCopyBufferToImage(g_cb, bounce ? s.buf : b, im->img, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)n, rg); vka_img_written(im);
        // PEANUTS(upstream-candidate): LEGO CITY UNDERCOVER moves texture storage with GPU buffer copies and the copy's result was only in the VkImage: the same bytes into the block-linear storage, in queue order
        if (!is3d) for (int z = 0; z < nz; z++) if (!vka_tex_b2t_mirror(g_cb, im, c->tex, lv_game, l0 + (unsigned)(c->r.zoffset + z), &c->r, bounce ? s.buf : b, (bounce ? s.off : o) + (VkDeviceSize)z * img, row, row * rows)) break;
    }
    else {
        vka_tex_gw_opaque(c->src, span);
        vk.vkCmdCopyImageToBuffer(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, bounce ? s.buf : b, (uint32_t)n, rg);
        if (bounce) {
            vka_barrier(g_cb);
            size_t wb = row, srow = S.copy_stride ? (size_t)S.copy_stride : wb, simg = S.copy_img_stride ? (size_t)S.copy_img_stride : srow * rows;
            for (int z = 0; z < nz; z++) for (size_t y = 0; y < rows; y++) { VkBufferCopy bc = {s.off + (z * rows + y) * wb, o + z * simg + y * srow, wb}; vk.vkCmdCopyBuffer(g_cb, s.buf, b, 1, &bc); }
        }
    }
    g_stat_ops++;
    vka_barrier(g_cb);
}
// PEANUTS(upstream-candidate): sRGB<->linear converting copy between formats for copy_t2t (Link's Awakening); general fix, not Peanuts-specific. Covers sconv_image below,
// the format-mismatch branch in copy_t2t and the plain-copy vs blit condition it changed (s->f.srgb / s->f.vk == d->f.vk && s->f.srgb == d->f.srgb checks further down).
// Scratch images of a real sRGB format for copy_t2t's sRGB ↔ linear conversions: one per format and size class, transfer use only, kept for the process (a 1080p one is 8 MiB;
// at most SCONV_N, then the conversion is refused and the plain blit runs). Every transfer op is ordered after the previous one by the replay's barriers, so one image serves every copy
enum { SCONV_N = 8 };   // PEANUTS: 8 (was 4): copy_t2t's copies through a shared image of another format use them too
static struct { VkImage img; VkDeviceMemory dm; VkFormat f; uint32_t w, h; } g_sconv[SCONV_N]; static int g_sconv_n;
// not: an image the caller already uses in this copy (a source and a destination scratch of one format must be two images: a blit cannot read and write one)
static VkImage sconv_image_not(VkFormat f, uint32_t w, uint32_t h, VkImage not) {
    for (int i = 0; i < g_sconv_n; i++) if (g_sconv[i].f == f && g_sconv[i].w >= w && g_sconv[i].h >= h && g_sconv[i].img != not) return g_sconv[i].img;
    if (g_sconv_n == SCONV_N) { VRED_ONCE("converting texture copy: no scratch image left for Vulkan format %u (%ux%u): copied without the conversion", f, w, h); return VK_NULL_HANDLE; }
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory dm = VK_NULL_HANDLE;
    VkResult r = vk.vkCreateImage(V.dev, &ci, NULL, &img);
    VkMemoryRequirements mr = {0}; if (!r) vk.vkGetImageMemoryRequirements(V.dev, img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    if (!r && ai.memoryTypeIndex == UINT32_MAX) r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!r) r = vk.vkAllocateMemory(V.dev, &ai, NULL, &dm);
    if (!r) r = vk.vkBindImageMemory(V.dev, img, dm, 0);
    if (r) { VRED_ONCE("converting texture copy: scratch image of Vulkan format %u %ux%u not made (%d): copied without the conversion", f, w, h, r); if (img) vk.vkDestroyImage(V.dev, img, NULL); if (dm) vk.vkFreeMemory(V.dev, dm, NULL); return VK_NULL_HANDLE; }
    vka_img_barrier(g_cb, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    g_sconv[g_sconv_n++] = (typeof(g_sconv[0])){img, dm, f, w, h};
    VLOG("converting texture copy: scratch image of Vulkan format %u %ux%u (%.1f MiB)", f, w, h, mr.size / 1048576.0);
    return img;
}
static VkImage sconv_image(VkFormat f, uint32_t w, uint32_t h) { return sconv_image_not(f, w, h, VK_NULL_HANDLE); }

// A scaled or mirrored depth copy into a format the driver has no blit destination for (vka_t2tpath.h T2T_DEPTH_DRAW): per layer, a full-viewport triangle over the destination
// rectangle (the present's rot.vert, its texture coordinates an affine map onto the source rectangle, so a mirror is a negative scale) whose fragment shader samples the source
// level (nearest, as the blit) and writes gl_FragDepth, the depth test ALWAYS. One pipeline per depth format. Mario Tennis Fever fills its 7168x7168 static shadow map's level 1
// with a scaled copy of level 0 (into a 3584x3584 texture over level 1); blitted on a driver without BLIT_DST for D32, that level stayed unwritten and shadows beyond about 50 units were lost
static struct { VkFormat f; VkPipeline p; } g_dcp[8]; static int g_ndcp;
static VkPipelineLayout g_dcp_lay; static VkDescriptorSetLayout g_dcp_dsl; static VkShaderModule g_dcp_vs, g_dcp_fs; static VkSampler g_dcp_smp;
static VkPipeline dcp_pipeline(VkFormat f) {
    for (int i = 0; i < g_ndcp; i++) if (g_dcp[i].f == f) return g_dcp[i].p;
    if (g_ndcp == 8 || !V.push_desc) return VK_NULL_HANDLE;
    VkResult r = 0;
    if (!g_dcp_lay) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 1, .pBindings = &b};
        VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT, 0, 6 * sizeof(float)};
        VkShaderModuleCreateInfo mv = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_rot_vert, .pCode = vka_rot_vert};
        VkShaderModuleCreateInfo mf = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_depthcopy_frag, .pCode = vka_depthcopy_frag};
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        if (!(r = vk.vkCreateDescriptorSetLayout(V.dev, &dl, NULL, &g_dcp_dsl))) {
            VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_dcp_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
            r = vk.vkCreatePipelineLayout(V.dev, &li, NULL, &g_dcp_lay);
        }
        if (!r) r = vk.vkCreateShaderModule(V.dev, &mv, NULL, &g_dcp_vs);
        if (!r) r = vk.vkCreateShaderModule(V.dev, &mf, NULL, &g_dcp_fs);
        if (!r) r = vk.vkCreateSampler(V.dev, &si, NULL, &g_dcp_smp);
        if (r) { VRED("scaled depth copy: layout / shaders / sampler %d", r); g_ndcp = 8; return VK_NULL_HANDLE; }
    }
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = g_dcp_vs, .pName = "main"},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = g_dcp_fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_ALWAYS};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .depthAttachmentFormat = f};
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &dss, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = g_dcp_lay};
    VkPipeline p = VK_NULL_HANDLE;
    if ((r = vk.vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &gi, NULL, &p))) { VRED_ONCE("scaled depth copy pipeline (format %d): %d", f, r); return VK_NULL_HANDLE; }
    g_dcp[g_ndcp++] = (typeof(g_dcp[0])){f, p};
    return p;
}
// ss, ds: the copy's subresources (image levels); x0..y1: the source rectangle (swapped for a mirror); dr: the destination rectangle. 0 = not done
static int t2t_depth_draw(vka_img *s, vka_img *d, VkImageSubresourceLayers ss, VkImageSubresourceLayers ds, int x0, int y0, int x1, int y1, VkRect2D dr) {
    if (!(s->usage & VK_IMAGE_USAGE_SAMPLED_BIT) || !(d->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) || s->depth > 1 || d->depth > 1) {
        VRED_ONCE("scaled depth copy (serial %llu → %llu): the source cannot be sampled or the destination cannot be a depth attachment: not done", (unsigned long long)s->serial, (unsigned long long)d->serial); return 0; }
    if (s->img == d->img && ss.mipLevel == ds.mipLevel) { VRED_ONCE("scaled depth copy within one level of one image: not done"); return 0; }
    VkPipeline p = dcp_pipeline(d->f.vk);
    if (!p) { VRED_ONCE("scaled depth copy (format %d): no pipeline (push descriptors: %d): not done", d->f.vk, V.push_desc); return 0; }
    uint32_t sw, sh; level_size(s, ss.mipLevel, &sw, &sh);
    float pc[6] = {(float)(x1 - x0) / sw, 0, 0, (float)(y1 - y0) / sh, (float)x0 / sw, (float)y0 / sh};   // uv = m * p + t, p = 0..1 over the viewport
    VkViewport v = {(float)dr.offset.x, (float)dr.offset.y, (float)dr.extent.width, (float)dr.extent.height, 0, 1};
    vka_barrier(g_cb);
    for (uint32_t i = 0; i < ds.layerCount; i++) {
        VkImageView sv = vka_view(s, s->f.view ? s->f.view : s->f.vk, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, ss.mipLevel, 1, ss.baseArrayLayer + i, 1, NULL);
        VkImageView dv = vka_view(d, d->f.vk, VK_IMAGE_VIEW_TYPE_2D, d->aspect, ds.mipLevel, 1, ds.baseArrayLayer + i, 1, NULL);
        if (!sv || !dv) return 0;
        VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = dr, .layerCount = 1, .pDepthAttachment = &a};
        VkDescriptorImageInfo ii = {g_dcp_smp, sv, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
        vk.vkCmdBeginRendering(g_cb, &ri);
        vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vk.vkCmdPushDescriptorSetKHR(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dcp_lay, 0, 1, &wr);
        vk.vkCmdPushConstants(g_cb, g_dcp_lay, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
        vk.vkCmdSetViewport(g_cb, 0, 1, &v); vk.vkCmdSetScissor(g_cb, 0, 1, &dr);
        vk.vkCmdDraw(g_cb, 3, 1, 0, 0);
        vk.vkCmdEndRendering(g_cb);
    }
    vka_dyn_invalidate();   // its pipeline replaced the draws' state
    static _Atomic int n; if (!atomic_exchange(&n, 1)) VLOG("scaled depth copy drawn (format %d has no BLIT_DST): serial %llu level %u → serial %llu level %u, %ux%u", d->f.vk,
                                                            (unsigned long long)s->serial, ss.mipLevel, (unsigned long long)d->serial, ds.mipLevel, dr.extent.width, dr.extent.height);
    return 1;
}
static void copy_t2t(const p_copy_t2t *c) {
    if (!c->src || !c->dst) return;
    vka_img *s = vka_tex_get_src(c->src, g_cb), *d = vka_tex_get(c->dst, g_cb);   // PEANUTS: the source is read (vka_tex_get_src)
    if (!s || !d) return;
    vka_tex_own(d, g_cb);
    // PEANUTS: the copy goes by the formats of the two textures the game named, not by their images'. A texture may be a view of an image of another format (textures of
    // two formats over one memory share an image: vka_tex.c, Learned view formats), and judged by the images a copy between two R11G11B10 textures, the second sharing an
    // R32 float texture's image, was a "format-changing" one: the blit converted the colour into the float image (red only), and what read the texture afterwards saw those
    // bits as R11G11B10: Super Mario Odyssey's water, crystal and other refracting materials drew flat bright green with a green bloom (AYN Thor, 2026-11-15; issue #21).
    // tsf / tdf: the textures' formats; fs / fd: that side's image has another format (the copy then goes through a scratch image of the texture's format when it converts)
    vka_fmt tsf = s->f, tdf = d->f, tq;
    if (c->src->d.format != s->d.format && vka_fmt_of(c->src->d.format, &tq) && tq.bpb == s->f.bpb && tq.bw == s->f.bw && tq.bh == s->f.bh) tsf = tq;
    if (c->dst->d.format != d->d.format && vka_fmt_of(c->dst->d.format, &tq) && tq.bpb == d->f.bpb && tq.bw == d->f.bw && tq.bh == d->f.bh) tdf = tq;
    int fs = tsf.vk != s->f.vk, fd = tdf.vk != d->f.vk;
    unsigned sl = c->has_sv && c->sv.set_levels ? c->sv.base_level : 0, dl = c->has_dv && c->dv.set_levels ? c->dv.base_level : 0;
    unsigned sz0 = c->has_sv && c->sv.set_layers ? c->sv.min_layer : 0, dz0 = c->has_dv && c->dv.set_layers ? c->dv.min_layer : 0;
    vka_tex_soft_copy(s, -1, g_cb); vka_tex_soft_copy(d, (int)dl, g_cb);   // (a soft texture copied from, or into at level 0: made whole first)
    if (!vka_img_lv(s, &sl) || !vka_img_lv(d, &dl)) return;
    // PEANUTS begin: resolution scale (vka_resscale.inc). With a scaled image in the copy, c becomes a copy of the record whose rectangles are in the images' pixels
    // (for any other copy it stays the record itself). same: the game named two rectangles of one size, which stays a plain copy between two scaled images (their
    // rectangles round to within a pixel of each other: the smaller extent is taken). Between a scaled and an unscaled image the unscaled one is scaled when it can be (a render target copied before its first pass, the window
    // texture a frame is copied into), else the copy converts: the blit below for float colour, and for depth, integer and resolves the scaled image goes back to 1x
    p_copy_t2t c_rs;
    if (vka_rs_on() && (s->rsc || d->rsc)) {
        NVNcopyRegion sr = c->sr, dr = c->dr; int same = sr.width == dr.width && sr.height == dr.height, lin = 0;
        int resolve = (c->flags & DM_COPY_RESOLVE) && s->samples > 1 && d->samples == 1;
        if (s->rsc != d->rsc) {
            vka_img *lo = s->rsc ? d : s, *hi = s->rsc ? s : d;
            if (resolve || vka_tex_rs_up(lo, g_cb) <= 0) {
                int conv = !resolve && s->aspect == VK_IMAGE_ASPECT_COLOR_BIT && d->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !s->f.kind && !d->f.kind && s->f.bw == 1 && d->f.bw == 1 && s->samples == 1 && d->samples == 1
                           && !(s->depth > 1) && !(d->depth > 1);
                if (conv) { same = 0; lin = 1; vka_rs_st.conv++; }
                else if (!vka_tex_rs_down(hi, g_cb, resolve ? RS_WHY_RESOLVE : RS_WHY_COPY_KIND)) {
                    vka_rs_st.skip++; VRED_ONCE("res scale: a texture copy between scaled serial %llu and an unscaled texture was left out (it could not be made 1x then)", (unsigned long long)hi->serial); return; }
            }
        }
        if (!vka_rs_rect(s, &sr.xoffset, &sr.yoffset, &sr.width, &sr.height) || !vka_rs_rect(d, &dr.xoffset, &dr.yoffset, &dr.width, &dr.height)) return;
        if (same) { if (dr.width < sr.width) sr.width = dr.width; else dr.width = sr.width; if (dr.height < sr.height) sr.height = dr.height; else dr.height = sr.height; }
        c_rs = *c; c_rs.sr = sr; c_rs.dr = dr; if (lin) c_rs.flags |= NVN_COPY_FLAGS_LINEAR_FILTER_BIT; c = &c_rs;   // (a change of scale is filtered, whatever the game asked of its same-size copy)
    }
    // PEANUTS end
    VkImageAspectFlags sa = s->aspect & (s->f.kind >= 3 ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT), da = d->aspect;
    if ((sa == VK_IMAGE_ASPECT_COLOR_BIT) != (da == VK_IMAGE_ASPECT_COLOR_BIT)) { VRED_ONCE("texture copy between a color and a depth texture (formats %#x → %#x)", c->src->d.format, c->dst->d.format); return; }
    sa &= da;
    int s3 = s->depth > 1, d3 = d->depth > 1, nz = c->sr.depth > 0 ? c->sr.depth : 1;
    VkImageSubresourceLayers ss = {sa, sl, s3 ? 0 : sz0 + (uint32_t)c->sr.zoffset, s3 ? 1 : (uint32_t)nz}, ds = {sa, dl, d3 ? 0 : dz0 + (uint32_t)c->dr.zoffset, d3 ? 1 : (uint32_t)nz};
    if (ss.baseArrayLayer + ss.layerCount > s->layers || ds.baseArrayLayer + ds.layerCount > d->layers) { VRED_ONCE("texture copy layers out of range"); return; }
    if (c->flags & DM_COPY_RESOLVE && s->samples > 1 && d->samples == 1) {
        // PEANUTS(upstream-candidate): Downsample resolves the part both textures have: the extent is the smaller of the two rectangles, kept inside both images' levels. The recording names
        // each whole texture (rec_downsample), and a game may resolve a larger multisample target into a smaller texture: Digimon Story Time Stranger keeps its 4x
        // 1920x1080 scene target in handheld mode, draws a 1280x720 viewport into it and downsamples into 1280x720 textures. Resolved with the source's 1920x1080 extent,
        // the region ran past the destination (invalid in Vulkan), and Adreno wrote the overflow into the image's own tiles: the left half of the picture in 16-pixel
        // tiles (issue #552)
        uint32_t sw, sh, dw, dh; level_size(s, sl, &sw, &sh); level_size(d, dl, &dw, &dh);
        int64_t rw = c->sr.width < c->dr.width ? c->sr.width : c->dr.width, rh = c->sr.height < c->dr.height ? c->sr.height : c->dr.height;
        if (rw > (int64_t)sw - c->sr.xoffset) rw = (int64_t)sw - c->sr.xoffset;
        if (rw > (int64_t)dw - c->dr.xoffset) rw = (int64_t)dw - c->dr.xoffset;
        if (rh > (int64_t)sh - c->sr.yoffset) rh = (int64_t)sh - c->sr.yoffset;
        if (rh > (int64_t)dh - c->dr.yoffset) rh = (int64_t)dh - c->dr.yoffset;
        if (rw <= 0 || rh <= 0 || c->sr.xoffset < 0 || c->sr.yoffset < 0 || c->dr.xoffset < 0 || c->dr.yoffset < 0) { VRED_ONCE("multisample resolve with no region inside both textures: not done"); return; }
        if ((rw != c->sr.width || rh != c->sr.height)) { static _Atomic int n; if (!atomic_exchange(&n, 1))
            VLOG("multisample resolve of %dx%d (serial %llu, %u samples) into %dx%d (serial %llu): the %lldx%lld both have", c->sr.width, c->sr.height, (unsigned long long)s->serial, s->samples,
                 c->dr.width, c->dr.height, (unsigned long long)d->serial, (long long)rw, (long long)rh); }
        VkImageResolve r = {ss, {c->sr.xoffset, c->sr.yoffset, 0}, ds, {c->dr.xoffset, c->dr.yoffset, 0}, {(uint32_t)rw, (uint32_t)rh, 1}};
        if (sa == VK_IMAGE_ASPECT_COLOR_BIT) vk.vkCmdResolveImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        else VRED_ONCE("depth resolve is not on Vulkan yet");
    } else if (c->sr.width == c->dr.width && c->sr.height == c->dr.height && !(c->flags & (NVN_COPY_FLAGS_MIRROR_X_BIT | NVN_COPY_FLAGS_MIRROR_Y_BIT | NVN_COPY_FLAGS_MIRROR_Z_BIT))
               && s->samples == d->samples && tsf.bpb == tdf.bpb && tsf.bw == tdf.bw && tsf.bh == tdf.bh
               && ((tsf.vk == tdf.vk && tsf.srgb == tdf.srgb) || sa != VK_IMAGE_ASPECT_COLOR_BIT || (tsf.kind && tsf.kind < 3 && tdf.kind && tdf.kind < 3))) {   // PEANUTS: srgb (see above); tsf / tdf: the textures' formats (above)
        // A plain copy only between equal formats (or depth / stencil, or integer to integer, which a blit cannot convert): NVN's copy converts the texels when the formats differ,
        // as nvn_mtl.m's copy_t2t draws it. The Legend of Zelda: Link's Awakening copies its B10G11R11 frame into the RGBA8 window every frame, the same size and 4 bytes a texel:
        // copied bit for bit, the packed float bits showed as rainbow bands over the whole picture (Thor, 2026-11-11); the blit below converts them
        static _Atomic int noted_; if (tsf.vk != tdf.vk && !atomic_exchange(&noted_, 1)) VLOG("texture copy between formats of one size, %#x → %#x (Vulkan %u → %u): copied as bits, not converted", c->src->d.format, c->dst->d.format, s->f.vk, d->f.vk);   // PEANUTS: tsf / tdf (above)
        VkImageCopy r = {ss, {c->sr.xoffset, c->sr.yoffset, s3 ? c->sr.zoffset : 0}, ds, {c->dr.xoffset, c->dr.yoffset, d3 ? c->dr.zoffset : 0}, {(uint32_t)c->sr.width, (uint32_t)c->sr.height, s3 ? (uint32_t)nz : 1}};
        vk.vkCmdCopyImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        // PEANUTS(upstream-candidate): a copy mirrored into storage is not a GPU-only write to the destination.
        if (vka_tex_mirror_mip(c, s, d)) { g_stat_ops++; vka_barrier(g_cb); return; }
    } else {   // a scaled, mirrored or format-changing copy: a blit (filtered with LINEAR_FILTER), or a draw into a depth format that is no blit destination (vka_t2tpath.h)
        // PEANUTS: the format the blit writes, which is asked for BLIT_DST: the destination's image, or the scratch image of the destination texture's format the copy
        // goes through below (a texture whose image has another format, or an sRGB destination of a linear source: sconv_image, one layer of a 2D colour texture)
        VkFormat bdf = d->f.vk;
        if (sa == VK_IMAGE_ASPECT_COLOR_BIT && !s3 && !d3 && nz == 1 && (fd || (tsf.srgb != tdf.srgb && tdf.srgb))) bdf = tdf.srgb ? tdf.view : tdf.vk;
        VkFormatProperties dp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, bdf, &dp);   // PEANUTS: bdf (upstream: d->f.vk)
        int path = t2t_path(0, tsf.kind, tdf.kind, tsf.bw > 1 || tdf.bw > 1, s->samples > 1 || d->samples > 1, (dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0);   // PEANUTS: tsf / tdf (above), the textures' formats where upstream asks the images'
        if (path == T2T_NONE) {
            VRED_ONCE("texture copy %#x → %#x needs a draw (integer, compressed, multisampled, stencil, or into a format that is no blit destination, VkFormat %d)", c->src->d.format, c->dst->d.format, bdf); return; }   // PEANUTS: bdf
        int x0 = c->sr.xoffset, x1 = x0 + c->sr.width, y0 = c->sr.yoffset, y1 = y0 + c->sr.height, t;
        if (c->flags & NVN_COPY_FLAGS_MIRROR_X_BIT) { t = x0; x0 = x1; x1 = t; }
        if (c->flags & NVN_COPY_FLAGS_MIRROR_Y_BIT) { t = y0; y0 = y1; y1 = t; }
        if (path == T2T_DEPTH_DRAW) {
            if (!t2t_depth_draw(s, d, ss, ds, x0, y0, x1, y1, (VkRect2D){{c->dr.xoffset, c->dr.yoffset}, {(uint32_t)c->dr.width, (uint32_t)c->dr.height}})) return;
            vka_img_written(d); g_stat_ops++; vka_barrier(g_cb); return;
        }
        VkImageBlit r = {ss, {{x0, y0, 0}, {x1, y1, 1}}, ds, {{c->dr.xoffset, c->dr.yoffset, 0}, {c->dr.xoffset + c->dr.width, c->dr.yoffset + c->dr.height, 1}}};
        VkFormatProperties fp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, tsf.vk, &fp);   // PEANUTS: tsf (above)
        VkFilter fl = (c->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT) && sa == VK_IMAGE_ASPECT_COLOR_BIT && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        // PEANUTS: a converting copy with a side whose image has another format than its texture (fs / fd, above): the blit must read and write the textures' formats, so
        // that side goes through a scratch image of the texture's format (sconv_image): the source's bytes copied raw into one, the blit made into another whose bytes
        // are then copied raw into the destination. One layer of a 2D colour texture; anything else is logged and blitted as before
        if (fs || fd) {
            static _Atomic int note_; VkImage t1 = VK_NULL_HANDLE, t2 = VK_NULL_HANDLE; VkImageSubresourceLayers ts = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            int ok = sa == VK_IMAGE_ASPECT_COLOR_BIT && !s3 && !d3 && nz == 1;
            // One texture sRGB and the other linear: an sRGB texture's image holds its UNORM twin, so the blit decodes and encodes only between scratch images of the
            // real sRGB formats (as the block below does for images of the textures' own formats): that side goes through a scratch too, whatever its image
            int us = fs || (tsf.srgb != tdf.srgb && tsf.srgb), ud = fd || (tsf.srgb != tdf.srgb && tdf.srgb);
            if (ok && us) ok = (t1 = sconv_image(tsf.srgb ? tsf.view : tsf.vk, (uint32_t)c->sr.width, (uint32_t)c->sr.height)) != VK_NULL_HANDLE;
            if (ok && ud) ok = (t2 = sconv_image_not(tdf.srgb ? tdf.view : tdf.vk, (uint32_t)c->dr.width, (uint32_t)c->dr.height, t1)) != VK_NULL_HANDLE;
            if (!atomic_exchange(&note_, 1)) VLOG("texture copy %#x → %#x between textures whose images have other formats (Vulkan %u in a %u image → %u in a %u image): %s", c->src->d.format, c->dst->d.format,
                                                  tsf.vk, s->f.vk, tdf.vk, d->f.vk, ok ? "converted through scratch images of the textures' formats" : "no scratch image for it: blitted between the images as they are");
            if (ok) {
                VkImage si = s->img; VkImageSubresourceLayers sx = ss; int bx0 = x0, bx1 = x1, by0 = y0, by1 = y1;
                if (us) {
                    VkImageCopy cp = {ss, {c->sr.xoffset, c->sr.yoffset, 0}, ts, {0, 0, 0}, {(uint32_t)c->sr.width, (uint32_t)c->sr.height, 1}};
                    vk.vkCmdCopyImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, t1, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
                    vka_barrier(g_cb);
                    si = t1; sx = ts; bx0 -= c->sr.xoffset; bx1 -= c->sr.xoffset; by0 -= c->sr.yoffset; by1 -= c->sr.yoffset;
                }
                if (ud) {
                    VkImageBlit b = {sx, {{bx0, by0, 0}, {bx1, by1, 1}}, ts, {{0, 0, 0}, {c->dr.width, c->dr.height, 1}}};
                    vk.vkCmdBlitImage(g_cb, si, VK_IMAGE_LAYOUT_GENERAL, t2, VK_IMAGE_LAYOUT_GENERAL, 1, &b, fl);
                    vka_barrier(g_cb);
                    VkImageCopy cp = {ts, {0, 0, 0}, ds, {c->dr.xoffset, c->dr.yoffset, 0}, {(uint32_t)c->dr.width, (uint32_t)c->dr.height, 1}};
                    vk.vkCmdCopyImage(g_cb, t2, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
                } else {
                    VkImageBlit b = {sx, {{bx0, by0, 0}, {bx1, by1, 1}}, ds, {{c->dr.xoffset, c->dr.yoffset, 0}, {c->dr.xoffset + c->dr.width, c->dr.yoffset + c->dr.height, 1}}};
                    vk.vkCmdBlitImage(g_cb, si, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, fl);
                }
                goto done;
            }
        }
        // PEANUTS: sconv_image (see above).
        // One side sRGB, the other linear: 8-bit sRGB images are stored as their UNORM twin, so a blit between the VkImages neither encodes on the write nor decodes on the
        // read, as the console's copy (and nvn_mtl.m's draw into the sRGB view) does. The blit goes through a scratch image of the real sRGB format: into it (the encode) and
        // then its bytes copied raw into the destination, or the source's bytes copied raw into it and blitted out (the decode). Link's Awakening's frame copy into its sRGB
        // window came out too dark without it (Thor, 2026-11-11)
        if (s->f.srgb != d->f.srgb && sa == VK_IMAGE_ASPECT_COLOR_BIT && !s3 && !d3 && nz == 1) {
            if (d->f.srgb) {
                VkImage t = sconv_image(d->f.view, (uint32_t)c->dr.width, (uint32_t)c->dr.height);
                if (t) {
                    VkImageSubresourceLayers ts = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    VkImageBlit b = {ss, {{x0, y0, 0}, {x1, y1, 1}}, ts, {{0, 0, 0}, {c->dr.width, c->dr.height, 1}}};
                    vk.vkCmdBlitImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, t, VK_IMAGE_LAYOUT_GENERAL, 1, &b, fl);
                    vka_barrier(g_cb);
                    VkImageCopy cp = {ts, {0, 0, 0}, ds, {c->dr.xoffset, c->dr.yoffset, 0}, {(uint32_t)c->dr.width, (uint32_t)c->dr.height, 1}};
                    vk.vkCmdCopyImage(g_cb, t, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
                    goto done;
                }
            } else {
                VkImage t = sconv_image(s->f.view, (uint32_t)c->sr.width, (uint32_t)c->sr.height);
                if (t) {
                    VkImageSubresourceLayers ts = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    VkImageCopy cp = {ss, {c->sr.xoffset, c->sr.yoffset, 0}, ts, {0, 0, 0}, {(uint32_t)c->sr.width, (uint32_t)c->sr.height, 1}};
                    vk.vkCmdCopyImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, t, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
                    vka_barrier(g_cb);
                    int tx0 = x0 - c->sr.xoffset, tx1 = x1 - c->sr.xoffset, ty0 = y0 - c->sr.yoffset, ty1 = y1 - c->sr.yoffset;   // the mirrored source rectangle, moved to the scratch's origin
                    VkImageBlit b = {ts, {{tx0, ty0, 0}, {tx1, ty1, 1}}, ds, {{c->dr.xoffset, c->dr.yoffset, 0}, {c->dr.xoffset + c->dr.width, c->dr.yoffset + c->dr.height, 1}}};
                    vk.vkCmdBlitImage(g_cb, t, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, fl);
                    goto done;
                }
            }
        }
        // PEANUTS: the blit goes into the destination's image after all (no scratch image was to be had, or none was needed for these two): BLIT_DST was asked
        // of the scratch image's format above, so it is asked of the image's here, and a format that is no blit destination is left as the rule above leaves it
        if (bdf != d->f.vk) {
            VkFormatProperties ip; vk.vkGetPhysicalDeviceFormatProperties(V.pd, d->f.vk, &ip);
            if (!(ip.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
                VRED_ONCE("texture copy %#x → %#x: no scratch image for the conversion, and the destination's image (VkFormat %d) is no blit destination: not done", c->src->d.format, c->dst->d.format, d->f.vk); return; }
        }
        vk.vkCmdBlitImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r, fl);
    }
done:
    // PEANUTS: pass the copied destination rectangle so BC alias sync copies only the updated region (e.g. UE4 RVT tiles)
    if (!d3 && c->dr.xoffset >= 0 && c->dr.yoffset >= 0 && c->dr.width > 0 && c->dr.height > 0)
        vka_img_written_rect(d, dl, ds.baseArrayLayer, ds.layerCount, (uint32_t)c->dr.xoffset, (uint32_t)c->dr.yoffset, (uint32_t)c->dr.width, (uint32_t)c->dr.height);
    else vka_img_written(d);
    g_stat_ops++;
    vka_barrier(g_cb);
}

// NVN2's DLSS (OP_DLSS, hle_nvn.c "NVN2's DLSS"): the network has no Vulkan counterpart, so the replay writes the output texture itself, so the game's post chain reads a
// picture (Fire Emblem Fortune's Weave's 3D was black with the evaluation dropped). DM_VK_DLSS (live) picks how: 4 = FSR 3.1 (vka_fsr3.c), 3 = Snapdragon GSR2 3-pass (the default), 2 = FSR 1 with
// the jitter taken out, both in vka_dlss.c; 1 = a bilinear blit of the input subrectangle to the output size (also what 2 and 3 fall back to); 0 leaves the output unwritten (A/B).
// The colour's and the output's sRGB-ness is the textures' (NVN formats), not their images': the replay stores an sRGB texture as its UNORM twin, and one image may be shared
// by a texture and its twin. An sRGB input is read through its decoding view and an sRGB output written encoded, as DLSS reads and writes them on the console; a blit, which
// moves the stored values as they are, is used only where both textures agree
static void dlss_eval(const p_dlss *o) {
    static uint64_t n;
    int mode = VKA_ENV("DM_VK_DLSS", 3);
    if (mode <= 0) return;
    const tex_t *ct = o->tex[DLSS_COLOR], *ot = o->tex[DLSS_OUTPUT];
    if (!ct || !ot) { VRED_ONCE("DLSS evaluation without an input colour or an output texture: skipped"); return; }
    vka_img *s = vka_tex_get(ct, g_cb), *d = vka_tex_get(ot, g_cb);
    if (!s || !d) return;
    // PEANUTS: DM_RES_SCALE: an upscaler stand-in works in the texels the game sized its input and output for: both at 1x (vka_resscale.inc)
    if (vka_rs_on() && ((s->rsc && !vka_tex_rs_down(s, g_cb, RS_WHY_STANDIN)) || (d->rsc && !vka_tex_rs_down(d, g_cb, RS_WHY_STANDIN)))) { vka_rs_st.skip++; return; }
    if ((s->aspect & VK_IMAGE_ASPECT_COLOR_BIT) == 0 || (d->aspect & VK_IMAGE_ASPECT_COLOR_BIT) == 0 || d->f.bw > 1 || d->samples > 1) {
        VRED_ONCE("DLSS stand-in: formats %#x → %#x: no colour input or an output a blit cannot write (compressed, depth or multisampled): the output stays unwritten", ct->d.format, ot->d.format); return; }
    vka_tex_own(d, g_cb);
    uint32_t sl = 0, dl = 0; if (!vka_img_lv(s, &sl) || !vka_img_lv(d, &dl)) return;
    int iw = o->iw > 0 ? o->iw : (int)s->w, ih = o->ih > 0 ? o->ih : (int)s->h, ow = o->ow > 0 ? o->ow : (int)d->w, oh = o->oh > 0 ? o->oh : (int)d->h;
    int sx = o->base[DLSS_COLOR][0], sy = o->base[DLSS_COLOR][1], dx = o->base[DLSS_OUTPUT][0], dy = o->base[DLSS_OUTPUT][1];
    if (sx < 0 || sy < 0 || dx < 0 || dy < 0 || sx + iw > (int)s->w || sy + ih > (int)s->h || dx + ow > (int)d->w || dy + oh > (int)d->h) {
        VRED_ONCE("DLSS stand-in: rectangles past the textures (input %d,%d %dx%d of %ux%u, output %d,%d %dx%d of %ux%u): clamped", sx, sy, iw, ih, s->w, s->h, dx, dy, ow, oh, d->w, d->h);
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        if (dx < 0) dx = 0;
        if (dy < 0) dy = 0;
        if (sx + iw > (int)s->w) iw = (int)s->w - sx;
        if (sy + ih > (int)s->h) ih = (int)s->h - sy;
        if (dx + ow > (int)d->w) ow = (int)d->w - dx;
        if (dy + oh > (int)d->h) oh = (int)d->h - dy;
        if (iw <= 0 || ih <= 0 || ow <= 0 || oh <= 0) return;
    }
    vka_fmt cf, of;
    if (!vka_fmt_of(ct->d.format, &cf)) cf = s->f;
    if (!vka_fmt_of(ot->d.format, &of)) of = d->f;
    const VkFormat sfmt = cf.vk == s->f.vk ? cf.view : VK_FORMAT_UNDEFINED;   // the texture's view format over its image (a format of its own: the image's view)
    const int in_srgb = sfmt != VK_FORMAT_UNDEFINED ? cf.srgb : s->f.srgb, enc = of.vk == d->f.vk ? of.srgb : d->f.srgb;
    {   // once per change: what the game hands DLSS (NGX's feature flags: 1 IsHDR, 2 MVLowRes, 4 MVJittered, 8 DepthInverted, 0x20 DoSharpening, 0x40 AutoExposure)
        static uint64_t last; uint64_t sig = (uint64_t)ct->d.format << 48 | (uint64_t)ot->d.format << 32 | o->flags;
        if (sig != last) { last = sig;
            VLOG("DLSS stand-in: colour NVN format %#x (VkFormat %d, %s), output NVN format %#x (VkFormat %d, %s), flags %#x (%s, auto exposure %s), pre-exposure %.3f",
                 ct->d.format, s->f.vk, in_srgb ? "sRGB: read decoded" : "linear", ot->d.format, d->f.vk, enc ? "sRGB: written encoded" : "linear", o->flags,
                 o->flags & 1 ? "HDR" : "LDR", o->flags & 0x40 ? "on" : "off", o->pre_exposure); }
    }
    if (mode == 4) {   // FSR 3.1 (vka_fsr3.c): its inputs as a copy record's rectangles; FSR 1 / bilinear when it cannot run
        p_dlss_t2t f = {0};
        f.c.src = ct; f.c.dst = ot; f.c.sr = (NVNcopyRegion){sx, sy, 0, iw, ih, 1}; f.c.dr = (NVNcopyRegion){dx, dy, 0, ow, oh, 1};
        f.depth = o->tex[DLSS_DEPTH]; f.motion = o->tex[DLSS_MOTION]; memcpy(f.jitter, o->jitter, sizeof f.jitter); memcpy(f.mv, o->mv, sizeof f.mv); f.reset = o->reset;
        vka_img *z = f.depth ? vka_tex_get(f.depth, g_cb) : NULL, *m = f.motion ? vka_tex_get(f.motion, g_cb) : NULL;
        if (vka_rs_on()) { if (z && z->rsc && !vka_tex_rs_down(z, g_cb, RS_WHY_STANDIN)) z = NULL; if (m && m->rsc && !vka_tex_rs_down(m, g_cb, RS_WHY_STANDIN)) m = NULL; }   // PEANUTS: DM_RES_SCALE: its depth and motion at 1x too, or left out
        if (!o->base[DLSS_DEPTH][0] && !o->base[DLSS_DEPTH][1] && !o->base[DLSS_MOTION][0] && !o->base[DLSS_MOTION][1] && vka_dlss_fsr3(g_cb, s, sfmt, d, enc, z, m, &f)) { vka_img_written(d); g_stat_ops++; return; }
        mode = 2;
    }
    if (mode >= 2 && vka_dlss_run(g_cb, o, mode, s, sl, sfmt, sx, sy, iw, ih, d, dl, enc, dx, dy, ow, oh)) { vka_img_written(d); g_stat_ops++; return; }
    if (in_srgb != enc) {   // the bilinear scale through the decoding view, encoded for an sRGB output: a blit would carry one texture's encoding into the other
        VkImageView v = (s->usage & VK_IMAGE_USAGE_SAMPLED_BIT) && s->samples == 1 && !s->f.kind ? vka_view(s, sfmt ? sfmt : s->f.view, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, sl, 1, 0, 1, NULL) : VK_NULL_HANDLE;
        uint32_t tw = s->w >> sl ? s->w >> sl : 1, th = s->h >> sl ? s->h >> sl : 1;
        if (vka_dlss_scale(g_cb, v, sx, sy, iw, ih, tw, th, d, dl, dx, dy, ow, oh, enc)) { vka_img_written(d); g_stat_ops++; return; }
        VRED_ONCE("DLSS stand-in: input and output differ in sRGB (NVN formats %#x → %#x) and the encoding copy cannot run: a blit, whose picture is off in brightness", ct->d.format, ot->d.format);
    }
    if ((s->f.kind && s->f.kind < 3) || s->f.kind != d->f.kind || s->f.bw > 1 || s->samples > 1) {
        VRED_ONCE("DLSS stand-in: formats %#x → %#x cannot be blitted (integer, compressed or multisampled): the output stays unwritten", ct->d.format, ot->d.format); return; }
    VkImageBlit r = {{VK_IMAGE_ASPECT_COLOR_BIT, sl, 0, 1}, {{sx, sy, 0}, {sx + iw, sy + ih, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, dl, 0, 1}, {{dx, dy, 0}, {dx + ow, dy + oh, 1}}};
    VkFormatProperties fp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, s->f.vk, &fp);
    VkFilter fl = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    vk.vkCmdBlitImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r, fl);
    vka_img_written(d); g_stat_ops++;
    vka_barrier(g_cb);
    n++;
    if (n == 1 || (!(n & (n - 1)) && n <= 4096))
        VLOG("DLSS stand-in (%s): %dx%d at %d,%d of %#x %ux%u → %dx%d at %d,%d of %#x %ux%u, reset %u, jitter %.3f %.3f (%llu evaluations)", fl == VK_FILTER_LINEAR ? "bilinear" : "nearest",
             iw, ih, sx, sy, ct->d.format, s->w, s->h, ow, oh, dx, dy, ot->d.format, d->w, d->h, o->reset, o->jitter[0], o->jitter[1], (unsigned long long)n);
}

static void not_yet(uint32_t op) {
    g_stat_skipped++;
    VRED_ONCE("DrawTexture (op %u) is not on Vulkan yet: skipped from now on", op);
}
static int rc_known(uint64_t a, uint64_t *v) {   // a counter at a: 1 = known (*v), 0 = unknown (the condition draws; Render conditions, above)
    const rc_ent *e = rcm_find(a);
    if (e && (e->kind == RCK_TS || VKA_ENV("DM_VK_RC_QUERY_MEM", 0) == 0)) {   // DM_VK_RC_QUERY_MEM=1: other counters' records read from memory, as before a9f7d1ac (A/B only)
        if (e->kind == RCK_CONST) return 0;
        if (!rc_sub_done(e->sub)) { if (e->kind != RCK_TS) return 0; *v = 0; return 1; }
    }
    if (!vka_addr(a, 8, NULL, NULL, NULL)) return 0;
    memcpy(v, (const void *)(uintptr_t)a, 8); return 1;
}
// DM_VK_RC_LOG=<lines>: render-conditional diagnostics, `rc` lines from the replay thread: each counter reset and report (type, address, submission), each condition (mode, the
// two counters as memory holds them at record time, the last report posted to each address, its submission and whether post_run has written it yet: "pending" = the value read
// is older than that report), and what the block it opened did (draws, clears and dispatches run or skipped, the first keys and clear targets)
static struct { uint64_t addr, sub; uint32_t type; } g_rcr[16384];   // the last report posted per address (open addressing)
static struct { int on, skip; uint32_t nd, nc, nx; uint64_t k[3]; char clr[200]; size_t cl; } g_rcb;
static int rcr_find(uint64_t a) { for (uint32_t i = (uint32_t)(a >> 4) & 16383, k = 0; k < 16384; k++, i = (i + 1) & 16383) if (g_rcr[i].addr == a || !g_rcr[i].addr) return (int)i; return -1; }
static void rcl_side(char *b, size_t n, uint64_t a) {
    uint64_t v = 0; int mem = vka_addr(a, 8, NULL, NULL, NULL) != 0; if (mem) memcpy(&v, (const void *)(uintptr_t)a, 8);
    const rc_ent *e = rcm_find(a); int pend = e && !rc_sub_done(e->sub);
    int i = rcr_find(a);
    if (i < 0 || !g_rcr[i].addr) { snprintf(b, n, "%#llx mem %llu%s, no report seen", (unsigned long long)a, (unsigned long long)v, mem ? "" : " (unmapped)"); return; }
    uint64_t d = atomic_load(&g_rc_done);
    snprintf(b, n, "%#llx mem %llu%s, last report type %u in sub %llu (%s)%s", (unsigned long long)a, (unsigned long long)v, mem ? "" : " (unmapped)", g_rcr[i].type, (unsigned long long)g_rcr[i].sub,
             g_rcr[i].sub == g_n_sub ? "this submission" : d >= g_rcr[i].sub ? "written" : "PENDING", !e ? "" : e->kind == RCK_CONST ? " [constant counter: unknown]" : !pend ? " [done: memory]" : e->kind == RCK_TS ? " [timestamp in flight: reads 0]" : " [counted query in flight: unknown]");
}
static void rcl_key(const prog_t *pr, uint64_t *k) {
    vka_progsh ps; if (!pr || !vka_prog_shaders(pr, &ps)) return;
    vka_shader *s = ps.sh[NVN_SHADER_STAGE_FRAGMENT] ? ps.sh[NVN_SHADER_STAGE_FRAGMENT] : ps.sh[NVN_SHADER_STAGE_COMPUTE] ? ps.sh[NVN_SHADER_STAGE_COMPUTE] : ps.sh[0] ? ps.sh[0] : ps.sh[7];
    if (s) *k = s->key;
}
static void rcl_flush(void) {
    if (!g_rcb.on) return;
    g_rcl--; VLOG("rc block: frame %llu %s: %u draws, %u clears, %u dispatches; keys %016llx %016llx %016llx; clears%s", (unsigned long long)g_frame, g_rcb.skip ? "SKIPPED" : "run",
                  g_rcb.nd, g_rcb.nc, g_rcb.nx, (unsigned long long)g_rcb.k[0], (unsigned long long)g_rcb.k[1], (unsigned long long)g_rcb.k[2], g_rcb.cl ? g_rcb.clr : " none");
    memset(&g_rcb, 0, sizeof g_rcb);
}
static void rcl_clear_note(const char *what, const tex_t *t) {
    if (g_rcb.cl >= sizeof g_rcb.clr - 48) return;
    g_rcb.cl += (size_t)snprintf(g_rcb.clr + g_rcb.cl, sizeof g_rcb.clr - g_rcb.cl, " %s", what);
    if (t) g_rcb.cl += (size_t)snprintf(g_rcb.clr + g_rcb.cl, sizeof g_rcb.clr - g_rcb.cl, "(ser %llu %ux%ux%u fmt %#x)", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format);
}
static void rcl_op(uint32_t op, const void *a) {   // after the op ran
    static int init; if (!init) { init = 1; g_rcl = VKA_ENV("DM_VK_RC_LOG", 0); }
    if (g_rcl <= 0) { g_rcl = 0; return; }
    if (g_frame < (uint64_t)VKA_ENV("DM_VK_RC_LOG_FROM", 0)) { if (op == OP_REPORT_COUNTER) { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8); int i = rcr_find(ad); if (i >= 0) { g_rcr[i].addr = ad; g_rcr[i].sub = g_n_sub; g_rcr[i].type = (uint32_t)t; } post((pop){4, 0, 0, 0, g_n_sub}); } return; }
    switch (op) {
    case OP_RESET_COUNTER: { uint64_t t; memcpy(&t, a, 8); g_rcl--; VLOG("rc reset: frame %llu sub %llu type %llu", (unsigned long long)g_frame, (unsigned long long)g_n_sub, (unsigned long long)t); break; }
    case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8);
        int i = rcr_find(ad); if (i >= 0) { g_rcr[i].addr = ad; g_rcr[i].sub = g_n_sub; g_rcr[i].type = (uint32_t)t; }
        post((pop){4, 0, 0, 0, g_n_sub});
        if (t != NVN_COUNTER_TYPE_TIMESTAMP && t != NVN_COUNTER_TYPE_TIMESTAMP_TOP) { g_rcl--; VLOG("rc report: frame %llu sub %llu type %llu at %#llx (draw %llu of the submission)", (unsigned long long)g_frame,
                                                                                                    (unsigned long long)g_n_sub, (unsigned long long)t, (unsigned long long)ad, (unsigned long long)(g_stat_draws - g_sub_draws0)); }
        break; }
    case OP_RENDER_COND: { const p_render_cond *rc = a; rcl_flush();
        if (rc->mode >= 2) { g_rcl--; VLOG("rc enable: frame %llu %d", (unsigned long long)g_frame, rc->mode == 2); break; }
        char x[200], y[200]; rcl_side(x, sizeof x, rc->addr); rcl_side(y, sizeof y, rc->addr + 16);
        g_rcl--; VLOG("rc cond: frame %llu sub %llu %s: %s | %s -> %s", (unsigned long long)g_frame, (unsigned long long)g_n_sub, rc->mode ? "draw if not equal" : "draw if equal", x, y, S.rc_skip ? "SKIP" : "draw");
        g_rcb.on = 1; g_rcb.skip = S.rc_skip; break; }
    case OP_DRAW: case OP_DRAW_IDX: if (g_rcb.on) { if (g_rcb.nd < 3) rcl_key(S.d.bst[NVN_SHADER_STAGE_FRAGMENT] ? S.d.bst[NVN_SHADER_STAGE_FRAGMENT] : S.d.bst[0] ? S.d.bst[0] : S.d.bst[7], &g_rcb.k[g_rcb.nd]); g_rcb.nd++; } break;
    case OP_DISPATCH: if (g_rcb.on) { if (g_rcb.nd + g_rcb.nx < 3) rcl_key(S.d.cprog, &g_rcb.k[g_rcb.nd + g_rcb.nx]); g_rcb.nx++; } break;
    case OP_CLEAR_COLOR: if (g_rcb.on) { const p_clear_color *c = a; g_rcb.nc++; rcl_clear_note("color", S.has_rt && c->index >= 0 && c->index < 8 && c->index < S.rt.n ? S.rt.color[c->index] : NULL); } break;
    case OP_CLEAR_DS: if (g_rcb.on) { g_rcb.nc++; rcl_clear_note("depth", S.has_rt ? S.rt.depth : NULL); } break;
    case OP_CLEAR_TEX: if (g_rcb.on) { const p_clear_tex *c = a; g_rcb.nc++; rcl_clear_note("tex", c->tex); } break;
    default: break;
    }
}

// Indirect mesh draws. NVN2's nvnCommandBufferDrawMeshTasksIndirect record is {count, first} (as its direct form's arguments: task workgroups, or mesh workgroups without a task
// shader; the Mac path nvn_geometry.inc mesh_tasks_draw / mdx_run), while vkCmdDrawMeshTasksIndirectEXT reads {x, y, z}: drawn from the record itself, x was the count, y the
// first workgroup (0 in practice, so nothing was drawn) and z the word after the record. The record is usually written on the GPU earlier in the submission (a culling
// compute: Ocarina of Time's foliage), so it is turned into {count, 1, 1} in scratch memory on the GPU, outside a render pass: when a pass is about to open and no scan was
// made since the last write that could change a record (a dispatch, buffer copy or fill, texture-to-buffer copy, inline update), mdx_scan looks ahead in replay order (this
// list, the lists that called it) up to that next write, copies every indirect mesh record it meets, and the draws find their copies (vka_mdx_args). A draw whose record
// was not copied that way (met inside an open pass after a scan) ends the pass and has its own copy made: a split, counted. The first workgroup is not applied (the
// translated task / mesh shaders read their workgroup's number as WorkgroupId.x; [RED] once when a record as the CPU sees it has one). DM_VK_MESH_IND=0 draws from the
// record itself, as before (nothing)
enum { MDX_MAX = 1024 };
static struct { uint64_t ind; VkBuffer buf; VkDeviceSize off; } g_mdx[MDX_MAX];
static int g_mdx_n; static uint64_t g_mdx_ep = 1, g_mdx_scan_ep, g_mdx_sub = ~0ull, g_mdx_copies, g_mdx_splits, g_mdx_scans;
static const uint8_t *g_xret[17]; static int g_nxret;   // exec's return points (the records after each OP_CALL being run), for the look-ahead
static void mdx_write(void) { if (g_mdx_n || g_mdx_scan_ep == g_mdx_ep) { g_mdx_ep++; g_mdx_n = 0; } }
static void mdx_sub(void) { if (g_mdx_sub != g_n_sub) { g_mdx_sub = g_n_sub; g_mdx_ep++; g_mdx_n = 0; } }
static int mdx_find(uint64_t ind) { for (int i = 0; i < g_mdx_n; i++) if (g_mdx[i].ind == ind) return i; return -1; }
static int mdx_on(void) { return vka_mesh_on() && VKA_ENV("DM_VK_MESH_IND", 1); }
static void mdx_copy(const uint64_t *inds, int n) {
    vka_span s;
    if (!n || g_mdx_n + n > MDX_MAX) { if (n) VRED_ONCE("indirect mesh draws: more than %d records between two writes: the rest drawn from their records", MDX_MAX); return; }
    if (!vka_scratch(16 * (VkDeviceSize)n, 16, &s)) { VRED_ONCE("indirect mesh draws: no scratch memory for the {count, 1, 1} copies"); return; }
    vka_barrier(g_cb);   // after what wrote the records
    for (int k = 0; k < n; k++) {
        VkBuffer b; VkDeviceSize o; VkDeviceSize d = s.off + 16 * (VkDeviceSize)k;
        if (!vka_gpu_addr(inds[k], 8, &b, &o) || (o & 3)) continue;   // PEANUTS: virtual pool indirect mesh
        VkBufferCopy c = {o, d, 4}; vk.vkCmdCopyBuffer(g_cb, b, s.buf, 1, &c);
        vk.vkCmdFillBuffer(g_cb, s.buf, d + 4, 8, 1);
        g_mdx[g_mdx_n].ind = inds[k]; g_mdx[g_mdx_n].buf = s.buf; g_mdx[g_mdx_n++].off = d; g_mdx_copies++;
        uint32_t w[2] = {0};
        if (vka_cpu_read(inds[k], w, sizeof w) && w[1]) VRED_ONCE("indirect mesh draw record at %#llx has first workgroup %u (as the CPU sees it): not applied", (unsigned long long)inds[k], w[1]);
    }
    vka_barrier(g_cb);   // before the indirect reads
    if (g_mdx_scans + g_mdx_splits == 1 || (g_mdx_scans + g_mdx_splits) % 20000 == 0)
        VLOG("indirect mesh draws: {count, first} records copied as {count, 1, 1}: %llu copies, %llu look-aheads, %llu render passes split for one", (unsigned long long)g_mdx_copies,
             (unsigned long long)g_mdx_scans, (unsigned long long)g_mdx_splits);
}
// The indirect mesh draws from record p on (this list, then the lists that called it) up to the next write that could change a record; the copies made
static void mdx_scan(const uint8_t *p) {
    enum { QMAX = 256 }; uint64_t q[QMAX]; int nq = 0;
    const uint8_t *ret[17]; int nret = g_nxret; memcpy(ret, g_xret, sizeof(ret[0]) * (size_t)nret);
    for (int guard = 0; guard < 200000 && nq < QMAX; guard++) {
        op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        if (h.op == OP_END) { if (!nret) break; p = ret[--nret]; continue; }
        if (h.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (h.op == OP_CALL) { if (nret == 17) break; ret[nret++] = p + h.size; memcpy(&p, a, 8); continue; }
        if (h.op == OP_DISPATCH || h.op == OP_COPY_B2B || h.op == OP_CLEAR_BUF || h.op == OP_COPY_T2B || h.op == OP_UPDATE_UB) break;
        if (h.op == OP_DRAW) { p_draw t; const p_draw *d = draw_rec(a, h.size, &t);
            if (d->prim == NVN_PRIM_MESH && d->ind && mdx_find(d->ind) < 0) { int dup = 0; for (int k = 0; k < nq && !dup; k++) dup = q[k] == d->ind; if (!dup) q[nq++] = d->ind; } }
        if (h.size < 8) break;
        p += h.size;
    }
    g_mdx_scan_ep = g_mdx_ep;
    if (nq) { g_mdx_scans++; mdx_copy(q, nq); }
}
// Before a draw record: the look-ahead when a pass is about to open, a pass split for an indirect mesh draw it did not cover
static void mdx_before_draw(const uint8_t *p, const p_draw *d) {
    if (!mdx_on()) return;
    mdx_sub();
    int ind_mesh = d && d->prim == NVN_PRIM_MESH && d->ind;
    if (!vka_rp_on()) { if (g_mdx_scan_ep != g_mdx_ep || (ind_mesh && mdx_find(d->ind) < 0)) mdx_scan(p); return; }
    if (ind_mesh && mdx_find(d->ind) < 0) { vka_rp_end(); g_mdx_splits++; mdx_scan(p); }
}
int vka_mdx_args(uint64_t ind, VkBuffer *b, VkDeviceSize *o) {
    if (!mdx_on()) return vka_gpu_addr(ind, 12, b, o) && !(*o & 3);   // PEANUTS: virtual pool indirect mesh
    int i = mdx_find(ind); if (i < 0) return 0;
    *b = g_mdx[i].buf; *o = g_mdx[i].off; return 1;
}

// Mesh draws through compute (vka_memu_draw.inc, docs/reference/rendering.md "Mesh draws through compute"): when a render pass is about to open, memu_scan looks ahead in
// replay order (this list, the lists that called it) for the mesh draws up to the next record that could change what their task / mesh shaders read or end the pass
// (anything memu_allowed does not take: a dispatch, copy, fill, inline update, barrier, render target change, wait, render condition), and has vka_draw.c record all their
// compute work there, before the pass: three walks of those records with the state as it will be at each draw (vka_state_op on a copy of the replay's). A mesh draw met
// in an open pass that no look-ahead reached ends the pass first (a split, counted). g_memu_cover: a look-ahead reached past the record being replayed (cleared by any
// record it stops at, and by a new submission)
// Game barriers (DM_VK_MESH_EMU_BAR=1, live; default 1, with DM_VK_BAR_KEEP): the look-ahead goes on past one, as most are taken inside the pass (vka_rp_game_barrier),
// so a mesh draw after a barrier between the draws of one pass no longer ends that pass (OoT: about 80 such barriers and 27 split passes a frame on an Adreno 740, Forgejo
// #249). A draw past a barrier is taken when its task and mesh shaders write no memory and sample no texture (vka_memu_draw.inc memu_hoistable); otherwise the look-ahead
// stops there. A barrier the replay does not take inside the pass (a draw before it wrote memory, or no pass open) drops the entries past it (vka_memu_bar_met)
// Why a look-ahead stopped (the replay statistics' "look-ahead stops" part): the record kind, by op; MEMU_STOP_LIMIT the batch's 128 draws, _HOIST a draw past a barrier
enum { MEMU_BEGIN, MEMU_ADD, MEMU_SETUP, MEMU_TASK, MEMU_DIST, MEMU_MESH, MEMU_END };
int vka_memu_batch(int phase, const vka_dstate *d, const p_draw *dw, const uint8_t *p, int idx, int bars);
int vka_memu_on(void); int vka_memu_has(const uint8_t *p); void vka_memu_cur(const uint8_t *p); void vka_memu_bar_met(int kept);
static int g_memu_cover; static uint64_t g_memu_sub = ~0ull; static vka_dstate g_memu_st;
enum { MEMU_STOP_BARRIER, MEMU_STOP_UB, MEMU_STOP_RT, MEMU_STOP_DISPATCH, MEMU_STOP_COPY, MEMU_STOP_WAIT, MEMU_STOP_COND, MEMU_STOP_OTHER, MEMU_STOP_LIMIT, MEMU_STOP_HOIST, MEMU_STOP_N };
static uint64_t g_memu_stop[MEMU_STOP_N];
static int memu_cross(void) { return VKA_ENV("DM_VK_MESH_EMU_BAR", 1) && VKA_ENV("DM_VK_BAR_KEEP", 1); }
// PEANUTS: render conditions and render targets the look-ahead crosses (Ocarina of Time on the AYN Thor, Turnip T30: agl puts a render condition before most model
// draws, and the look-ahead stopped at every one: 21 stops a frame, 2.2 mesh draws a batch, 11.5 render passes split a frame for a mesh draw the look-ahead had not
// reached, the 960x540 scene pass opened 30-50 times a frame, each time stored and loaded again). DM_VK_MESH_EMU_RC=1 (live; default the profile's vk_opt mesh_rc, off without it): the look-ahead goes on past a
// render condition, and takes the mesh draws after one whatever the condition will say (unknown when the look-ahead runs: a draw the replay then skips only leaves its
// compute work unused, its entry taken: vka_exec.c OP_DRAW); a draw whose task or mesh shader writes memory after a crossed condition stops it (the write must not happen
// for a skipped draw). DM_VK_MESH_EMU_RT=1 (live; default vk_opt mesh_rt): a SET_RT of the targets already bound (the pass goes on: DM_VK_PASS_KEEP) does not stop it either
static int memu_rc_cross(void) { return VKA_ENV("DM_VK_MESH_EMU_RC", vka_opt(VKA_OPT_MESH_RC)) != 0; }
static int memu_rt_cross(const void *a) { int vka_rt_same_bound(const p_set_rt *rt, const p_set_rt *cur, int has_cur); return VKA_ENV("DM_VK_MESH_EMU_RT", vka_opt(VKA_OPT_MESH_RT)) && VKA_ENV("DM_VK_PASS_KEEP", 1) && vka_rt_same_bound((const p_set_rt *)a, &S.rt, S.has_rt); }
int vka_memu_rc_crossed;   // the walk crossed a render condition before the draw it hands over (vka_memu_draw.inc MEMU_ADD)
// PEANUTS: DM_VK_MESH_EMU_RTX=1 (live; default the profile's vk_opt mesh_rtx, off without it): the look-ahead also goes on past a SET_RT of other targets, so one batch
// prepares the mesh draws of the passes that follow (each pass of them no longer ends for a batch of its own: the scene pass reopened 18 times a frame in Ocarina of Time,
// 14.5 batches). A mesh draw past one must be hoistable (vka_memu_draw.inc memu_hoistable: it writes no memory and samples no texture, which a pass between may have drawn);
// a game barrier outside a pass still drops the entries past it (vka_memu_bar_met)
static int memu_rtx(void) { return VKA_ENV("DM_VK_MESH_EMU_RTX", vka_opt(VKA_OPT_MESH_RTX)) != 0; }
int vka_memu_rt_crossed;   // the walk crossed a SET_RT of other targets before the draw it hands over (MEMU_ADD)
static int memu_stop_kind(uint32_t op) {
    switch (op) {
    case OP_BARRIER: return MEMU_STOP_BARRIER;
    case OP_UPDATE_UB: return MEMU_STOP_UB;
    case OP_SET_RT: return MEMU_STOP_RT;
    case OP_DISPATCH: return MEMU_STOP_DISPATCH;
    case OP_CLEAR_BUF: case OP_CLEAR_TEX: case OP_COPY_B2B: case OP_COPY_B2T: case OP_COPY_T2B: case OP_COPY_T2T: return MEMU_STOP_COPY;
    case OP_WAIT_EVENT: case OP_WAIT_SYNC: case OP_SIGNAL_EVENT: return MEMU_STOP_WAIT;
    case OP_RENDER_COND: return MEMU_STOP_COND;
    default: return MEMU_STOP_OTHER;
    }
}
// The replay statistics' part: per frame, the look-ahead's stops that ended a walk with mesh draws, by what stopped it
void vka_memu_stop_stats(char *b, size_t n, double frames) {
    static uint64_t s0[MEMU_STOP_N]; uint64_t t = 0; for (int i = 0; i < MEMU_STOP_N; i++) t += g_memu_stop[i] - s0[i];
    if (frames <= 0 || !t) { if (n) b[0] = 0; memcpy(s0, g_memu_stop, sizeof s0); return; }
    static const char *const nm[MEMU_STOP_N] = {"barrier", "inline update", "render targets", "dispatch", "copy / clear", "wait / event", "render condition", "other", "128 draws", "a draw past a barrier"};
    size_t o = (size_t)snprintf(b, n, "mesh look-ahead stops per frame:");
    for (int i = 0; i < MEMU_STOP_N && o < n; i++) if (g_memu_stop[i] != s0[i]) o += (size_t)snprintf(b + o, n - o, " %s %.1f,", nm[i], (g_memu_stop[i] - s0[i]) / frames);
    if (o < n && o && b[o - 1] == ',') b[o - 1] = 0;
    memcpy(s0, g_memu_stop, sizeof s0);
}
static int memu_allowed(uint32_t op) {
    switch (op) {
    case OP_END: case OP_JUMP: case OP_BEGIN: case OP_CALL: case OP_DRAW: case OP_DRAW_IDX: case OP_SCISSOR: case OP_COPY_STRIDE: case OP_CLEAR_COLOR: case OP_CLEAR_DS:
    case OP_REPORT_COUNTER: case OP_RESET_COUNTER: case OP_FENCE_SYNC: case OP_VIEWPORTS: case OP_DEPTH_RANGE: case OP_BIND_PROGRAM: case OP_BIND_STATE: case OP_BIND_VATTR:
    case OP_BIND_VSTREAM: case OP_BIND_VBUF: case OP_BIND_VBUF1: case OP_BIND_UBO: case OP_BIND_UBO_SMALL: case OP_BIND_SSBO: case OP_BIND_TEX: case OP_BIND_TEX1: case OP_BIND_SAMP:
    case OP_BIND_IMG: case OP_STENCIL: case OP_POLY_OFFSET: case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: case OP_BLEND_COLOR: case OP_DEPTH_CLAMP: case OP_TF_BIND: case OP_TF_STATE:
    case OP_RAST_DISCARD: case OP_VP_SWIZZLE: case OP_PRIM_RESTART: case OP_ALPHA_REF: case OP_PUSH_CONST: return 1;
    case OP_PATCH_SIZE: return 1;   // PEANUTS(upstream-candidate)
    case OP_DISCARD: return 1;      // PEANUTS: (vka_rp_discard)
    default: return 0;
    }
}
// One walk from record p; phase MEMU_ADD counts the mesh draws it hands over (the later walks meet the same ones in the same order, and pass over those MEMU_ADD did not
// take); phase -1 only says whether there is one, without the state. Game barriers are crossed when memu_cross (counted: each draw's entry keeps how many it crossed)
static int memu_walk(const uint8_t *p, int phase) {
    const uint8_t *ret[17]; int nret = g_nxret, n = 0, bars = 0, cross = memu_cross(), stop = -1; int rcs = 0, rcx = memu_rc_cross(), rtxs = 0, rtxx = memu_rtx(); memcpy(ret, g_xret, sizeof(ret[0]) * (size_t)nret);   // PEANUTS: rcs, rcx (above)
    if (phase >= 0) memcpy(&g_memu_st, &S.d, sizeof g_memu_st);
    for (int guard = 0; guard < 200000; guard++) {
        op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        if (h.op == OP_END) { if (!nret) break; p = ret[--nret]; continue; }
        if (h.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (h.op == OP_CALL) { if (nret == 17) break; ret[nret++] = p + h.size; memcpy(&p, a, 8); continue; }
        if (h.op == OP_BARRIER && cross && h.size >= 8) { bars++; p += h.size; continue; }
        if (h.op == OP_RENDER_COND && rcx && h.size >= 8) { rcs++; p += h.size; continue; }   // PEANUTS (memu_rc_cross)
        if (h.op == OP_SET_RT && h.size >= 8 && memu_rt_cross(a)) { p += h.size; continue; }   // PEANUTS: the targets already bound (memu_rt_cross)
        if (h.op == OP_SET_RT && h.size >= 8 && rtxx) { rtxs++; p += h.size; continue; }   // PEANUTS: other targets (memu_rtx)
        if (!memu_allowed(h.op) || h.size < 8) { stop = memu_stop_kind(h.op); break; }
        if (h.op == OP_DRAW) { p_draw t; const p_draw *d = draw_rec(a, h.size, &t);
            if (d->prim == NVN_PRIM_MESH && !d->mdi_cnt) {
                if (n == 128) { stop = MEMU_STOP_LIMIT; break; }
                if (phase < 0) return 1;
                vka_memu_rc_crossed = rcs > 0;   // PEANUTS
                vka_memu_rt_crossed = rtxs > 0;   // PEANUTS
                if (!vka_memu_batch(phase, &g_memu_st, d, p, n, bars)) { stop = MEMU_STOP_HOIST; break; }
                n++; } }
        else if (h.op != OP_DRAW_IDX && phase >= 0) vka_state_op(&g_memu_st, h.op, a);
        p += h.size;
    }
    if (phase == MEMU_ADD && n && stop >= 0) g_memu_stop[stop]++;
    return n;
}
static void memu_scan(const uint8_t *p) {
    g_memu_cover = 1;
    vka_memu_batch(MEMU_BEGIN, NULL, NULL, NULL, 0, 0);   // (also with no mesh draw ahead: an entry of the last batch the replay passed over is not taken later)
    if (S.rc_skip || !memu_walk(p, -1)) return;   // (most passes have no mesh draw: no state copied for them)
    if (!memu_walk(p, MEMU_ADD)) return;
    vka_memu_batch(MEMU_SETUP, NULL, NULL, NULL, 0, 0);
    memu_walk(p, MEMU_TASK);
    vka_memu_batch(MEMU_DIST, NULL, NULL, NULL, 0, 0);
    memu_walk(p, MEMU_MESH);
    vka_memu_batch(MEMU_END, NULL, NULL, NULL, 0, 0);
}
// DM_VK_MEMU_GATE (live, default 1): no look-ahead in a game whose shader library has no task or mesh shader (vka_shader_lib_mesh 0): none of its draws can be a mesh
// draw. Breath of the Wild (an NVN1 game) spent ~2 % of its replay thread in memu_walk on Qualcomm's driver, which has no mesh shaders (DM_VK_PROF_SAMPLE, 2026-11-17)
static void memu_before_draw(const uint8_t *p, const p_draw *d) {
    if (!vka_memu_on()) return;
    { int vka_shader_lib_mesh(void); if (!vka_shader_lib_mesh() && VKA_ENV("DM_VK_MEMU_GATE", 1)) return; }
    if (g_memu_sub != g_n_sub) { g_memu_sub = g_n_sub; g_memu_cover = 0; }
    int mesh = d && d->prim == NVN_PRIM_MESH;
    if (!vka_rp_on()) { if (!g_memu_cover || (mesh && !vka_memu_has(p))) memu_scan(p); }
    else if (mesh && !vka_memu_has(p)) { vka_rp_end(); vka_memu_n_splits++; memu_scan(p); }
    vka_memu_cur(p);   // (after the look-ahead: the next entry of this record in the batch, which moves past it; a record met twice in one look-ahead has an entry per meeting)
}

static void seg_write(const void *a) { struct { VkCommandBuffer cb; VkPipelineStageFlagBits st; uint32_t q; } w; memcpy(&w, a, sizeof w); qf.write(w.cb, w.st, g_sqp, w.q); }
// NVN queue waits (vka_qsched.h): the replay worker answers whether a wait holds (vka_wait_pass); one that does not ends the replay of this submission here, and its continuation
// (the record after the wait and the return points of the lists that called it) is written to g_pk for vka_rp_resume. Replays outside the worker pass every wait
int vka_wait_pass(uint32_t op, const void *a, const uint8_t *rec);   // vka_worker.c
void vka_event_replayed(volatile uint32_t *w, uint32_t mode, uint32_t v);
static qs_cont *g_pk;
// A later record of an indirect-count multi-draw that its first record makes whole (vka_draw.c vka_mdi_gpu): nothing of its own to record
static int mdi_rest(uint32_t op, const void *a, uint32_t size) {   // (a multi-draw's record is always whole: hle_nvn.c rec_draw; a plain draw's stops before ind)
    if (op == OP_DRAW) { if (size - 8 < sizeof(p_draw)) return 0; const p_draw *d = a; return d->mdi_cnt && d->mdi_i > 0 && vka_mdi_gpu(0, d->prim, d->mdi_n, d->mdi_stride); }   // PEANUTS: bounded draw ranges
    if (op == OP_DRAW_IDX) { if (size - 8 < sizeof(p_draw_idx)) return 0; const p_draw_idx *d = a; return d->mdi_cnt && d->mdi_i > 0 && vka_mdi_gpu(1, d->prim, d->mdi_n, d->mdi_stride); }
    return 0;
}
static int exec(const uint8_t *p, int depth) {   // 1: parked at a wait (g_pk holds where it goes on)
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        const void *a = p + 8;
        if ((h.op == OP_DRAW || h.op == OP_DRAW_IDX) && h.size >= 8 && mdi_rest(h.op, a, h.size)) { p += h.size; continue; }
        if (g_memu_cover && !memu_allowed(h.op) && !(h.op == OP_BARRIER && memu_cross()) && !(h.op == OP_RENDER_COND && memu_rc_cross()) && !(h.op == OP_SET_RT && (memu_rt_cross(a) || memu_rtx())))   // PEANUTS: RENDER_COND, SET_RT
            g_memu_cover = 0;   // (mesh draws through compute: the look-ahead stopped here)
        int bar_kept = 0;   // a game barrier taken inside the open pass (vka_rp_game_barrier): no pass end, no full barrier
        switch (h.op) {   // GPU work other than a dispatch: after the barrier the dispatches before it left pending (vka_draw.c "Dispatch order"), and before a part ends at a draw
        case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_TEX: case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_CLEAR_TEX: case OP_CLEAR_BUF: case OP_COPY_B2B: case OP_COPY_B2T:
        case OP_COPY_T2B: case OP_COPY_T2T: case OP_REPORT_COUNTER: vka_disp_settle(g_cb); break;   // PEANUTS: OP_UPDATE_UB settles only on fallback / flush
        default: break;
        }
        // PEANUTS begin: flush outside-pass deferred inline uniform updates before the next GPU consumer.
        // OP_SIGNAL_EVENT / OP_FENCE_SYNC publish only on GPU completion (after sub_commit / submission end flush,
        // and any waiter goes through OP_WAIT_EVENT / OP_WAIT_SYNC); OP_REPORT_COUNTER only writes queries or posts
        // completion records; OP_RENDER_COND evaluates rc_known() on the CPU from completed report records.
        if (h.op != OP_UPDATE_UB) {
            switch (h.op) {
            case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_TEX: case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_CLEAR_TEX: case OP_CLEAR_BUF:
            case OP_COPY_B2B: case OP_COPY_B2T: case OP_COPY_T2B: case OP_COPY_T2T: case OP_DISPATCH: case OP_DLSS: case OP_BARRIER:
            case OP_WAIT_EVENT: case OP_WAIT_SYNC: case OP_TF_STATE:
                if (!vka_rp_is_open()) vka_ub_flush();
                break;
            default: break;
            }
        }
        // PEANUTS end
        if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) chunk_check();   // before a draw that opens a new pass
        switch (h.op) {   // a render pass a draw opened stays open across draws and state; anything else closes it first
        case OP_END: case OP_BEGIN: case OP_JUMP: case OP_CALL: case OP_SIGNAL_EVENT: case OP_REPORT_COUNTER: case OP_FENCE_SYNC: case OP_RENDER_COND: case OP_RESET_COUNTER: case OP_WAIT_EVENT: case OP_WAIT_SYNC:
        case OP_SCISSOR: case OP_COPY_STRIDE: case OP_UPDATE_UB: case OP_DRAW: case OP_DRAW_IDX: break;
        case OP_DISCARD: break;   // PEANUTS: no pass end (vka_rp_discard)
        case OP_SET_RT: if (g_cb && !vka_pass_keep()) vka_rp_end(); else if (g_cb) vka_rp_set_rt((const p_set_rt *)a); break;
        case OP_BARRIER: if (g_cb) { int32_t bits; memcpy(&bits, a, 4); bar_kept = vka_rp_game_barrier((uint32_t)bits); if (!bar_kept) vka_rp_end(); }
                         if (vka_memu_on()) { vka_memu_bar_met(bar_kept); if (!bar_kept) g_memu_cover = 0; }   // (the batch's entries past a barrier not taken in the pass go: vka_memu_draw.inc)
                         break;
        case OP_CLEAR_COLOR: case OP_CLEAR_DS: break;   // the pass is ended by the next draw over other targets, or the clear (vka_rp_clear)
        default: if (g_cb && !vka_state_op(&S.d, h.op, a)) vka_rp_end(); else if (!g_cb) vka_state_op(&S.d, h.op, a); break;
        }
        // PEANUTS: work that may write a discarded target before its next pass: the discard no longer stands (vka_rp_discard)
        if (h.op == OP_COPY_B2T || h.op == OP_COPY_T2T || h.op == OP_CLEAR_TEX || h.op == OP_DISPATCH || h.op == OP_DLSS || h.op == OP_DRAW_TEX || h.op == OP_WAIT_EVENT || h.op == OP_WAIT_SYNC) vka_rp_discard_forget();
        switch (h.op) {
        case OP_END: return 0;
        case OP_BEGIN: break;
        case OP_JUMP: memcpy(&p, a, 8); continue;
        case OP_CALL: { uint64_t t; memcpy(&t, a, 8);
            if (depth < 16) { g_xret[g_nxret++] = p + h.size; int pk = exec((const uint8_t *)(uintptr_t)t, depth + 1); g_nxret--; if (pk) return 1; } else VRED_ONCE("command lists nested deeper than 16");
            break; }
        case OP_SIGNAL_EVENT: { uint64_t val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, (const uint8_t *)a + 8, 4); memcpy(&v, (const uint8_t *)a + 12, 4); post((pop){1, m, v, 0, val});
            vka_event_replayed((volatile uint32_t *)(uintptr_t)val, m, v); break; }
        case OP_WAIT_EVENT: case OP_WAIT_SYNC:
            if (g_pk && !vka_wait_pass(h.op, a, p)) {
                if (g_nxret > QS_NRET) { VRED_ONCE("a wait inside command lists nested deeper than %d: passed", QS_NRET); break; }
                g_pk->p = p + h.size; g_pk->nret = g_nxret; memcpy(g_pk->ret, g_xret, sizeof(g_xret[0]) * (size_t)g_nxret);
                return 1;
            }
            break;
        case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8);
            uint32_t q = 0;
            if (g_sqp && g_cb && g_sq_n < SEGQ && (t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP)) {
                q = (uint32_t)(g_sq_base + g_sq_n++) + 1;
                struct { VkCommandBuffer cb; VkPipelineStageFlagBits st; uint32_t q; } w = {g_cb, t == NVN_COUNTER_TYPE_TIMESTAMP_TOP ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, q - 1};
                if (!vka_enc_call(seg_write, &w, sizeof w)) seg_write(&w);
                vka_rp_note_ts();
            }
            int counted = t == NVN_COUNTER_TYPE_SAMPLES_PASSED && oq_report(ad, (uint32_t)t);   // (Occlusion queries: its record is written by oq_done)
            if (q) g_slot_nq[g_sq_base / SEGQ] = g_sq_n;
            if (!counted) post((pop){2, 0, q, (uint32_t)t, ad, q ? atomic_load(&g_slot_use[g_sq_base / SEGQ]) : 0});
            if (DM_GAME_RENDER_COND) rc_note(ad, t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP ? RCK_TS : counted ? RCK_OQ : RCK_CONST);
            if (atomic_load_explicit(&g_synclog, memory_order_relaxed) > 0) VLOG("sync report: frame %llu type %llu at draw %llu of the submission, part %d, recording at %.2f ms", (unsigned long long)g_frame,
                                                                           (unsigned long long)t, (unsigned long long)(g_stat_draws - g_sub_draws0), g_nx + 1, ms_now());
            break; }
        case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); s->fence = g_cur_fence ? g_cur_fence : vka_fence_last() + 1; s->fenced = 1; break; }   // the fence this submission commits with
        case OP_RENDER_COND: { const p_render_cond *rc = a;
            S.rc_pred = 0;   // PEANUTS(plus): DM_VK_RC_GPU: a new condition (or none) replaces the last
            if (rc->mode >= 2) S.rc_skip = rc->mode == 3;
            else { uint64_t x, y; int known = rc_known(rc->addr, &x) && rc_known(rc->addr + 16, &y); S.rc_skip = known && (rc->mode ? x == y : x != y);
                   // PEANUTS(plus): DM_VK_RC_GPU (Occlusion queries): an unknown condition on a counted report of an earlier submission, decided on the GPU
                   int m = !known && g_cb ? rcg_mode() : 0; uint64_t off; int inv;
                   if (m && rcg_init() && rcg_pred(rc, &off, &inv)) { if (m == 2) { S.rc_skip = 1; g_rcgs_cpu++; } else { S.rc_pred = off + 1; S.rc_inv = inv; g_rcgs_gpu++; } }
                   else if (!known && m) g_rcgs_no++; }
            break; }
        case OP_RESET_COUNTER: { uint64_t t; memcpy(&t, a, 8); if (t == NVN_COUNTER_TYPE_SAMPLES_PASSED) oq_reset(); break; }
        case OP_CLEAR_BUF: mdx_write(); if (g_cb) { const p_clear_buf *cb = a; vka_rw_pre(g_cb); buf_fill(cb->addr, cb->size, cb->value); vka_barrier(g_cb); vka_rw_point(g_cb, 'f', 0, cb->value, cb->addr); } break;
        case OP_COPY_B2B: mdx_write(); if (g_cb) { uint64_t s_, d, n; memcpy(&s_, a, 8); memcpy(&d, (const uint8_t *)a + 8, 8); memcpy(&n, (const uint8_t *)a + 16, 8); vka_rw_pre(g_cb); buf_copy(s_, d, n); vka_barrier(g_cb); vka_rw_point(g_cb, 'c', 0, s_, d); } break;
        case OP_UPDATE_UB: mdx_write(); g_n_ub++; if (g_cb) { uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8); if (!n) break; /* PEANUTS */ if (!vka_rp_ub_defer(d, n, (const uint8_t *)a + 16)) { vka_rp_end(); vka_ub_flush(); vka_disp_settle(g_cb); /* PEANUTS: flush outside-pass UBs and settle dispatches before fallback */ vka_rw_pre(g_cb); buf_update((const uint8_t *)a + 16, d, n); vka_barrier(g_cb); vka_rw_point(g_cb, 'u', 0, n, d); } } break;
        case OP_SET_RT: S.rt = *(const p_set_rt *)a; S.has_rt = 1; break;
        case OP_DISCARD: if (g_cb) vka_rp_discard(&S.rt, S.has_rt, ((const p_discard *)a)->mask); break;   // PEANUTS (vka_draw.c)
        case OP_SCISSOR: S.sc = *(const p_scissor *)a; S.has_sc = 1; break;
        case OP_COPY_STRIDE: { const p_copy_stride *cs = a; if (cs->image) S.copy_img_stride = cs->stride; else S.copy_stride = cs->stride; break; }
        case OP_CLEAR_COLOR: if (!S.rc_skip && g_cb) clear_color(a); break;
        case OP_CLEAR_DS: if (!S.rc_skip && g_cb) clear_ds(a); break;
        case OP_CLEAR_TEX: if (!S.rc_skip && g_cb) clear_tex(a); break;
        case OP_COPY_B2T: if (g_cb) copy_bt(a, 1); break;
        case OP_COPY_T2B: mdx_write(); if (g_cb) { vka_rw_pre(g_cb); copy_bt(a, 0); vka_rw_point(g_cb, 't', 0, 0, 0); } break;
        case OP_COPY_T2T: if (g_cb) copy_t2t(a); break;
        case OP_DLSS: if (!S.rc_skip && g_cb) dlss_eval(a); break;
        case OP_BARRIER: if (g_cb && !bar_kept) { int32_t bits; memcpy(&bits, a, 4); if (!vka_gbar_game(g_cb, (uint32_t)bits)) vka_barrier(g_cb); } break;   // (vka_gbar.c: between dispatches, a compute-to-compute barrier at the next one)
        case OP_DRAW: if (S.rc_skip) vka_rtlog_skip(&S.rt, S.has_rt, &S.d, "skipped by a render condition");
                      if (!S.rc_skip && g_cb) { p_draw t; const p_draw *d = draw_rec(a, h.size, &t); g_stat_draws++; mdx_before_draw(p, d); memu_before_draw(p, d); uint64_t sk = 0; if (g_oq_count) vka_draw_stats(NULL, &sk, NULL, NULL);
                          rcg_draw(1); vka_draw(&S.d, &S.rt, S.has_rt, &S.sc, S.has_sc, d, NULL); rcg_draw(0); oq_lost(sk); } else if (!S.rc_skip && g_oq_count) g_oq_lost++;
                      if (S.rc_skip && g_cb && vka_memu_on()) { p_draw t; const p_draw *d = draw_rec(a, h.size, &t); if (d->prim == NVN_PRIM_MESH && vka_memu_has(p)) vka_memu_cur(p); }   // PEANUTS: a skipped mesh draw the look-ahead prepared past a render condition takes its entry (memu_rc_cross)
                      break;
        case OP_DRAW_IDX: if (S.rc_skip) vka_rtlog_skip(&S.rt, S.has_rt, &S.d, "skipped by a render condition");
                          if (!S.rc_skip && g_cb) { p_draw_idx t; g_stat_draws++; mdx_before_draw(p, NULL); memu_before_draw(p, NULL); uint64_t sk = 0; if (g_oq_count) vka_draw_stats(NULL, &sk, NULL, NULL);
                          rcg_draw(1); vka_draw(&S.d, &S.rt, S.has_rt, &S.sc, S.has_sc, NULL, draw_idx_rec(a, h.size, &t)); rcg_draw(0); oq_lost(sk); } else if (!S.rc_skip && g_oq_count) g_oq_lost++; break;
        case OP_DISPATCH: mdx_write(); if (!S.rc_skip && g_cb) vka_dispatch(&S.d, a); break;
        case OP_TF_STATE: vka_tf_state(a, g_cb); break;   // PEANUTS: transform feedback's byte counts, and what was captured copied out at End / Pause (vka_tf.c); the state itself: vka_state_op above
        case OP_DRAW_TEX: not_yet(h.op); if (!S.rc_skip && g_oq_count) { g_oq_lost++; g_oqs_skip++; } break;
        default: break;   // state: taken by vka_state_op above
        }
        if (g_rcl) rcl_op(h.op, a);
        if (h.size < 8) { VRED("command record of size %u at %p (op %u): the list is cut here", h.size, (const void *)p, h.op); return 0; }
        p += h.size;
    }
}
// A gate at a wait of the submission being replayed (vka_worker.c): what it recorded so far goes to the queue as a part of its own (when a part is left), so only the
// commands after the wait wait for the gate; at a submission's first wait nothing is recorded yet and its first submission waits. ev: the gate's host event (vka_dev.c
// "Gates"): the commands after the wait wait for it too, with the host's writes before it in scope (the CPU's writes before its signal, made after this went to the queue)
typedef struct { VkCommandBuffer cb; VkEvent ev; } gate_ev_arg;
static void gate_ev_wait(const void *a) {   // (on the encoder thread when it is on: in order with the calls before)
    gate_ev_arg ga; memcpy(&ga, a, sizeof ga);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vk.vkCmdWaitEvents(ga.cb, 1, &ga.ev, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 1, &mb, 0, NULL, 0, NULL);
}
void vka_rp_gate(uint64_t g, VkEvent ev) {
    if (g_cb && g_nx < NCHUNK && g_stat_ops > g_sub_ops0) { vka_disp_settle(g_cb); vka_rp_end(); chunk(); g_n_cut[VKC_GATE]++; }
    if (g > g_gate_next) g_gate_next = g;   // (two gates before a submission: the later one, as gates open in order)
    if (g_cb && ev) {   // (outside a pass: a wait with the host stage may not be in one)
        vka_rp_end();
        gate_ev_arg ga = {g_cb, ev};
        if (!vka_enc_call(gate_ev_wait, &ga, sizeof ga)) gate_ev_wait(&ga);
    }
}
void vka_rp_exec(const uint8_t *handle, uint64_t fence) { if (fence) g_cur_fence = fence; if (handle) { g_pk = NULL; g_nxret = 0; exec(handle, 0); } }
// The worker's replay of one handle of a submission: 1 when it stopped at a wait that does not hold yet (out: where it goes on)
int vka_rp_exec_pk(const uint8_t *handle, uint64_t fence, qs_cont *out) {
    if (fence) g_cur_fence = fence;
    if (!handle) return 0;
    g_pk = out; g_nxret = 0; int r = exec(handle, 0); g_pk = NULL; g_nxret = 0;
    return r;
}
// Goes on where a park stopped (c): the rest of the innermost list, then each caller's rest, outermost last
int vka_rp_resume(const qs_cont *c, uint64_t fence, qs_cont *out) {
    if (fence) g_cur_fence = fence;
    qs_cont k = *c; int r = 0;
    g_pk = out; g_nxret = k.nret; memcpy(g_xret, k.ret, sizeof(g_xret[0]) * (size_t)k.nret);
    if (exec(k.p, k.nret)) r = 1;
    for (int i = k.nret - 1; !r && i >= 0; i--) { g_nxret = i; if (exec(k.ret[i], i)) r = 1; }
    g_pk = NULL; g_nxret = 0;
    return r;
}
#endif
