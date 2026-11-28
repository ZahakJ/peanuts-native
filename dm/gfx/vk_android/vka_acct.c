// PEANUTS(plus): first-principles accounting (DM_VK_ACCT=1, restart; off = nothing changes). Measures where a frame's time goes, to set against the console doing the
// same frame on about the same raw hardware (Switch 2 handheld: 1,536 Ampere lanes at 561 MHz, 1.71 TFLOPS, 68 GB/s; Adreno 740 at 680 MHz: about 1.74 TFLOPS, 67 GB/s).
// It rides on the GPU profiler's steps (vka_gprof.c: a step is what the replay recorded between two of its full barriers, one render pass or one dispatch or the copies
// of one op) in the frames that profiler takes (DM_VK_GPUPROF_AUTO, default 120 under the accounting) and adds, per step:
//  - the GPU's hardware counters through VK_KHR_performance_query (Turnip reads the Adreno's perfcounters around the step); the device's whole list is logged once
//    ("acct hw counters:" lines), DM_VK_ACCT_HWC=<name>,<name>,... picks them (default: a set for shader ALU / stalls / texture cache / DRAM / LRZ / blend / vertex fetch;
//    a name matches exactly, else as a substring, case ignored; one that would need a second pass of the query is dropped and logged);
//  - a pipeline statistics query (input vertices and primitives, vertex / clipping / fragment / compute invocations): the work the GPU ran;
//  - what the game asked for in the step (vka_gp_note: vertices x instances of its draws, its mesh draws, its dispatches' workgroups).
// Per shader key it keeps the guest code's length (hle_nvn.c: 16-byte Ampere instruction slots, NOPs apart), the SPIR-V module's instructions by kind (memory by storage
// class, address math, flow, compares, conversions, NaN-exact forms, ALU ...) and the driver's own instruction count (DM_VK_SH_STATS, which the accounting turns on
// for every shader), and the GPU time of each pixel shader from the profiler's per-draw split frames (DM_VK_GPUPROF_SPLIT, if set) and of each compute shader.
// Every summary window (DM_VK_GPUPROF_SUM seconds, default 30) the log gets "acct hw", "acct work", "acct expansion" and "acct table" lines: the last is the one-page
// "where the time goes" table (docs/reference/accounting.md). It costs the queries' reads in profiled frames only; nothing when off
#if defined(__ANDROID__)
#include "vka.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

enum { NQ = 8192, NC = 40, NST = 7, NROW = 768, NKEY = 4096 };
static int g_on = -1;
int vka_acct_on(void) { if (g_on < 0) { char b[16]; g_on = vka_env_str("DM_VK_ACCT", b, sizeof b) && strcmp(b, "0") ? 1 : 0; } return g_on; }

// ---- The device: the extension, its feature, the counters
static int g_x;   // VK_KHR_performance_query asked for
static VkPhysicalDevicePerformanceQueryFeaturesKHR g_f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PERFORMANCE_QUERY_FEATURES_KHR};
void vka_acct_dev_ext(int has, const char **dext, uint32_t *ndext, uint32_t room) {
    if (!vka_acct_on()) return;
    if (!has) { VLOG("acct: the driver has no VK_KHR_performance_query (Turnip offers it only with TU_DEBUG=perfc in env.txt): no hardware counters (pipeline statistics and the rest still taken)"); return; }
    if (*ndext >= room) { VRED("acct: no room for VK_KHR_performance_query in the device's extensions"); return; }
    dext[(*ndext)++] = VK_KHR_PERFORMANCE_QUERY_EXTENSION_NAME; g_x = 1;
}
void *vka_acct_chain(void *chain) { if (!g_x) return chain; g_f.pNext = chain; return &g_f; }

static int g_ready;   // the pools are made
static VkQueryPool g_pp, g_ps;   // performance query, pipeline statistics
static uint32_t g_nc; static uint32_t g_ci[NC]; static char g_cn[NC][64]; static VkPerformanceCounterStorageKHR g_cst[NC]; static VkPerformanceCounterUnitKHR g_cu[NC];
static PFN_vkCmdBeginQuery g_bq; static PFN_vkCmdEndQuery g_eq; static PFN_vkCmdResetQueryPool g_rq; static PFN_vkGetQueryPoolResults g_gr;
int vka_acct_perf_on(void) { return g_ready && g_pp; }   // the replay's submissions carry VkPerformanceQuerySubmitInfoKHR (pass 0)
static void img_hook(void); static void img_print(const char *label);   // the UBWC audit (below)

static const char *const g_def_hwc[] = {
    // cycles and busy
    "PERF_CP_ALWAYS_COUNT", "PERF_RBBM_ALWAYS_COUNT", "PERF_RBBM_STATUS_MASKED", "PERF_CP_BUSY_CYCLES", "PERF_PC_BUSY_CYCLES",
    // shader processor: busy, ALU, stalls, occupancy, instructions
    "PERF_SP_BUSY_CYCLES", "PERF_SP_ALU_WORKING_CYCLES", "PERF_SP_EFU_WORKING_CYCLES", "PERF_SP_NON_EXECUTION_CYCLES", "PERF_SP_STALL_CYCLES_TP", "PERF_SP_STALL_CYCLES_VPC",
    "PERF_SP_STALL_CYCLES_UCHE", "PERF_SP_STALL_CYCLES_RB", "PERF_SP_WAVE_CONTEXTS", "PERF_SP_WAVE_CONTEXT_CYCLES", "PERF_SP_WAVE_IDLE_CYCLES",
    "PERF_SP_FS_STAGE_FULL_ALU_INSTRUCTIONS", "PERF_SP_FS_STAGE_HALF_ALU_INSTRUCTIONS", "PERF_SP_FS_STAGE_EFU_INSTRUCTIONS", "PERF_SP_FS_STAGE_TEX_INSTRUCTIONS",
    "PERF_SP_VS_STAGE_FULL_ALU_INSTRUCTIONS", "PERF_SP_CS_INSTRUCTIONS", "PERF_SP_GM_LOAD_INSTRUCTIONS", "PERF_SP_GM_STORE_INSTRUCTIONS", "PERF_SP_LM_LOAD_INSTRUCTIONS",
    // texture, caches, memory
    "PERF_TP_BUSY_CYCLES", "PERF_TP_L1_CACHELINE_REQUESTS", "PERF_TP_L1_CACHELINE_MISSES", "PERF_UCHE_READ_REQUESTS_TP", "PERF_UCHE_VBIF_READ_BEATS_TP",
    "PERF_UCHE_VBIF_READ_BEATS_SP", "PERF_UCHE_VBIF_READ_BEATS_VFD", "PERF_UCHE_STALL_CYCLES_ARBITER", "PERF_GBIF_AXI0_READ_DATA_BEATS_TOTAL", "PERF_GBIF_AXI0_WRITE_DATA_BEATS_TOTAL",
    // fixed function: vertex fetch, raster, LRZ, blend
    "PERF_VFD_BUSY_CYCLES", "PERF_RAS_FULLY_COVERED_8X4_TILES", "PERF_LRZ_TOTAL_PIXEL", "PERF_LRZ_VISIBLE_PIXEL_AFTER_LRZ", "PERF_RB_BUSY_CYCLES", "PERF_RB_Z_PASS", "PERF_RB_Z_FAIL",
};
static int ci_eq(const char *a, const char *b) { return !strcasecmp(a, b); }
static int ci_has(const char *h, const char *n) { size_t ln = strlen(n); for (; *h; h++) if (!strncasecmp(h, n, ln)) return 1; return 0; }

void vka_acct_dev_ready(void) {
    if (!vka_acct_on()) return;
    g_bq = (PFN_vkCmdBeginQuery)vk.vkGetDeviceProcAddr(V.dev, "vkCmdBeginQuery"); g_eq = (PFN_vkCmdEndQuery)vk.vkGetDeviceProcAddr(V.dev, "vkCmdEndQuery");
    g_rq = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool"); g_gr = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    PFN_vkCreateQueryPool cqp = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
    if (!g_bq || !g_eq || !g_rq || !g_gr || !cqp) { VRED("acct: no query entry points"); return; }
    // the pipeline statistics
    VkQueryPoolCreateInfo sci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS, .queryCount = NQ,
        .pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT | VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
            VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
            VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT};
    VkResult r = cqp(V.dev, &sci, NULL, &g_ps);
    VLOG("acct: pipeline statistics query pool: %s (%d)", r ? "not made" : "made", (int)r);
    if (r) g_ps = VK_NULL_HANDLE;
    // the hardware counters
    if (g_x) {
        VLOG("acct: VK_KHR_performance_query features: performanceCounterQueryPools %u, performanceCounterMultipleQueryPools %u", g_f.performanceCounterQueryPools, g_f.performanceCounterMultipleQueryPools);
        PFN_vkEnumeratePhysicalDeviceQueueFamilyPerformanceQueryCountersKHR en = (PFN_vkEnumeratePhysicalDeviceQueueFamilyPerformanceQueryCountersKHR)
            vk.vkGetInstanceProcAddr(V.inst, "vkEnumeratePhysicalDeviceQueueFamilyPerformanceQueryCountersKHR");
        PFN_vkGetPhysicalDeviceQueueFamilyPerformanceQueryPassesKHR gp = (PFN_vkGetPhysicalDeviceQueueFamilyPerformanceQueryPassesKHR)
            vk.vkGetInstanceProcAddr(V.inst, "vkGetPhysicalDeviceQueueFamilyPerformanceQueryPassesKHR");
        PFN_vkAcquireProfilingLockKHR acq = (PFN_vkAcquireProfilingLockKHR)vk.vkGetDeviceProcAddr(V.dev, "vkAcquireProfilingLockKHR");
        uint32_t n = 0;
        if (!g_f.performanceCounterQueryPools || !en || !gp || en(V.pd, V.qf, &n, NULL, NULL) || !n) VLOG("acct: hardware counters: none (feature %u, entry points %d, %u counters)", g_f.performanceCounterQueryPools, en && gp, n);
        else {
            VkPerformanceCounterKHR *c = calloc(n, sizeof *c); VkPerformanceCounterDescriptionKHR *d = calloc(n, sizeof *d);
            for (uint32_t i = 0; c && d && i < n; i++) { c[i].sType = VK_STRUCTURE_TYPE_PERFORMANCE_COUNTER_KHR; d[i].sType = VK_STRUCTURE_TYPE_PERFORMANCE_COUNTER_DESCRIPTION_KHR; }
            if (c && d && en(V.pd, V.qf, &n, c, d) >= 0) {
                VLOG("acct hw counters: %u on queue family %u (index category/name unit storage scope; units 0 generic 1 %% 2 ns 3 bytes 4 B/s 5 K 6 W 7 V 8 A 9 Hz 10 cycles)", n, V.qf);
                char line[1000]; size_t ln = 0;
                for (uint32_t i = 0; i < n; i++) {
                    ln += (size_t)snprintf(line + ln, sizeof line - ln, " [%u] %s/%s u%d s%d c%d;", i, d[i].category, d[i].name, (int)c[i].unit, (int)c[i].storage, (int)c[i].scope);
                    if (ln > 800 || i + 1 == n) { VLOG("acct hw counters:%s", line); ln = 0; line[0] = 0; }
                }
                // the selection: one pass
                char *lst = calloc(1, 4096); const char *pat[96]; int np = 0;
                if (lst && vka_env_str("DM_VK_ACCT_HWC", lst, 4096) && strcmp(lst, "1")) { for (char *t = strtok(lst, ","); t && np < 96; t = strtok(NULL, ",")) { while (*t == ' ') t++; if (*t) pat[np++] = t; } }
                else for (size_t i = 0; i < sizeof g_def_hwc / sizeof *g_def_hwc; i++) pat[np++] = g_def_hwc[i];
                char drop[1200]; size_t dn = 0; drop[0] = 0;
                for (int p = 0; p < np && g_nc < NC; p++) {
                    int hit = -1;
                    for (uint32_t i = 0; i < n && hit < 0; i++) if (ci_eq(d[i].name, pat[p])) hit = (int)i;
                    for (uint32_t i = 0; i < n && hit < 0; i++) if (ci_has(d[i].name, pat[p])) hit = (int)i;
                    if (hit < 0) { if (dn < sizeof drop) dn += (size_t)snprintf(drop + dn, sizeof drop - dn, " %s (no such counter);", pat[p]); continue; }
                    int dup = 0; for (uint32_t k = 0; k < g_nc; k++) if (g_ci[k] == (uint32_t)hit) dup = 1;
                    if (dup) continue;
                    g_ci[g_nc] = (uint32_t)hit;
                    VkQueryPoolPerformanceCreateInfoKHR pci = {VK_STRUCTURE_TYPE_QUERY_POOL_PERFORMANCE_CREATE_INFO_KHR, .queueFamilyIndex = V.qf, .counterIndexCount = g_nc + 1, .pCounterIndices = g_ci};
                    uint32_t passes = 0; gp(V.pd, &pci, &passes);
                    if (passes != 1) { if (dn < sizeof drop) dn += (size_t)snprintf(drop + dn, sizeof drop - dn, " %s (a pass more: %u);", d[hit].name, passes); continue; }
                    snprintf(g_cn[g_nc], sizeof g_cn[0], "%s", d[hit].name); g_cst[g_nc] = c[hit].storage; g_cu[g_nc] = c[hit].unit; g_nc++;
                }
                free(lst);
                char sel[1600]; size_t sn = 0; sel[0] = 0;
                for (uint32_t k = 0; k < g_nc && sn < sizeof sel; k++) sn += (size_t)snprintf(sel + sn, sizeof sel - sn, " %s", g_cn[k]);
                VLOG("acct hw counters: %u taken (one pass):%s", g_nc, sel);
                if (dn) VLOG("acct hw counters: not taken:%s", drop);
                if (g_nc) {
                    VkQueryPoolPerformanceCreateInfoKHR pci = {VK_STRUCTURE_TYPE_QUERY_POOL_PERFORMANCE_CREATE_INFO_KHR, .queueFamilyIndex = V.qf, .counterIndexCount = g_nc, .pCounterIndices = g_ci};
                    VkQueryPoolCreateInfo qci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .pNext = &pci, .queryType = VK_QUERY_TYPE_PERFORMANCE_QUERY_KHR, .queryCount = NQ};
                    VkResult pr = cqp(V.dev, &qci, NULL, &g_pp);
                    VkAcquireProfilingLockInfoKHR ai = {VK_STRUCTURE_TYPE_ACQUIRE_PROFILING_LOCK_INFO_KHR, .timeout = UINT64_MAX};
                    VkResult lr = pr || !acq ? VK_ERROR_FEATURE_NOT_PRESENT : acq(V.dev, &ai);
                    VLOG("acct hw counters: query pool %s (%d), profiling lock %s (%d)", pr ? "not made" : "made", (int)pr, lr ? "not taken" : "taken", (int)lr);
                    if (pr || lr) g_pp = VK_NULL_HANDLE;
                }
            }
            free(c); free(d);
        }
    }
    img_hook();   // the UBWC audit (below)
    g_ready = g_pp || g_ps;
    VLOG("acct: on (DM_VK_ACCT): %u hardware counters, pipeline statistics %s; a block every summary window (DM_VK_GPUPROF_SUM)", g_pp ? g_nc : 0, g_ps ? "on" : "off");
}

// ---- Steps: queries between the profiler's marks, the game's asks noted in each
typedef struct { uint64_t gvert, gdraw, mdraw, mwork, cdisp, cwg; uint8_t dt, dw, dc, memu; } asks_t;   // dt..memu: the step's last draw's depth test / write / compare, drawn through compute
static asks_t g_cur, *g_ask;            // g_ask[i]: the step that ends at mark i
static uint8_t *g_ended;                 // query i was ended (its step ends at mark i + 1)
static double *g_hv; static uint8_t *g_hok;   // per query: the counters
static uint64_t (*g_sv)[NST]; static uint8_t *g_sok;
static int g_open; static VkCommandBuffer g_ocb; static uint32_t g_oq; static uint64_t g_lost;
static int alloc_steps(void) {
    if (g_ask) return 1;
    g_ask = calloc(NQ, sizeof *g_ask); g_ended = calloc(NQ, 1); g_hv = calloc((size_t)NQ * NC, sizeof *g_hv); g_hok = calloc(NQ, 1); g_sv = calloc(NQ, sizeof *g_sv); g_sok = calloc(NQ, 1);
    return g_ask && g_ended && g_hv && g_hok && g_sv && g_sok;
}
void vka_acct_depth(int dt, int dw, int dc, int memu) { g_cur.dt = (uint8_t)dt; g_cur.dw = (uint8_t)dw; g_cur.dc = (uint8_t)dc; g_cur.memu = (uint8_t)memu; }   // vka_draw.c draw_body
void vka_acct_note(char k, uint64_t work) {
    if (k == 'v') { g_cur.gdraw++; g_cur.gvert += work; } else if (k == 'm') { g_cur.mdraw++; g_cur.mwork += work; } else if (k == 'c') { g_cur.cdisp++; g_cur.cwg += work; }
}
// At the profiler's mark i (after its encoder sync, in GPU order): kind 0 barrier, 1 submission start, 2 part start, 3 commit, 4 part end
void vka_acct_mark(VkCommandBuffer cb, uint32_t i, int kind) {
    if (!vka_acct_on() || !alloc_steps() || i >= NQ) return;
    g_ask[i] = g_cur; memset(&g_cur, 0, sizeof g_cur);
    if (!g_ready) return;
    if (g_open) {
        if (g_ocb == cb) { if (g_pp) g_eq(cb, g_pp, g_oq); if (g_ps) g_eq(cb, g_ps, g_oq); g_ended[g_oq] = 1; } else g_lost++;   // (one left open in an earlier command buffer: not read)
        g_open = 0;
    }
    if (kind == 3 || kind == 4) return;
    if (g_pp) g_bq(cb, g_pp, i, 0);
    if (g_ps) g_bq(cb, g_ps, i, 0);
    g_open = 1; g_ocb = cb; g_oq = i; g_ended[i] = 0;
}
void vka_acct_reset(VkCommandBuffer cb) {   // the profiled frame's first command buffer, before its first mark
    if (!vka_acct_on() || !alloc_steps()) return;
    memset(&g_cur, 0, sizeof g_cur); g_open = 0;
    if (!g_ready) return;
    memset(g_ended, 0, NQ);
    if (g_pp) g_rq(cb, g_pp, 0, NQ);
    if (g_ps) g_rq(cb, g_ps, 0, NQ);
}
static double res_val(const VkPerformanceCounterResultKHR *r, VkPerformanceCounterStorageKHR s) {
    switch (s) { case VK_PERFORMANCE_COUNTER_STORAGE_INT32_KHR: return r->int32; case VK_PERFORMANCE_COUNTER_STORAGE_INT64_KHR: return (double)r->int64;
    case VK_PERFORMANCE_COUNTER_STORAGE_UINT32_KHR: return r->uint32; case VK_PERFORMANCE_COUNTER_STORAGE_UINT64_KHR: return (double)r->uint64;
    case VK_PERFORMANCE_COUNTER_STORAGE_FLOAT32_KHR: return r->float32; default: return r->float64; }
}
static uint64_t g_hw_read, g_hw_fail;
void vka_acct_read(uint32_t n) {   // the profiled frame is done on the GPU: its n marks' queries
    if (!vka_acct_on() || !g_ask) return;
    memset(g_hok, 0, NQ); memset(g_sok, 0, NQ);
    if (!g_ready) return;
    for (uint32_t q = 0; q + 1 < n && q < NQ; q++) {
        if (!g_ended[q]) continue;
        if (g_pp) {
            VkPerformanceCounterResultKHR r[NC];
            if (!g_gr(V.dev, g_pp, q, 1, sizeof(VkPerformanceCounterResultKHR) * g_nc, r, sizeof(VkPerformanceCounterResultKHR) * g_nc, 0)) {
                for (uint32_t k = 0; k < g_nc; k++) g_hv[(size_t)q * NC + k] = res_val(&r[k], g_cst[k]);
                g_hok[q] = 1; g_hw_read++;
            } else g_hw_fail++;
        }
        if (g_ps) {
            uint64_t s[NST + 1];
            if (!g_gr(V.dev, g_ps, q, 1, sizeof s, s, sizeof s, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) && s[NST]) { memcpy(g_sv[q], s, sizeof g_sv[q]); g_sok[q] = 1; }
        }
    }
}

// ---- Rows: the summary's rows (vka_gprof.c agg), the window's sums
typedef struct { double hw[NC]; uint64_t hwn; uint64_t st[NST]; uint64_t stn; asks_t a; double area; uint64_t reopen; double reopen_ms; } row_t;
static row_t *g_row; static row_t g_tot; static double g_gap_ms, g_reopen_ms; static uint64_t g_reopen, g_openings, g_frames;
static char g_prev_pass[64]; static int g_prev_kind;
void vka_acct_rows_reset(void) {
    if (!vka_acct_on()) return;
    if (!g_row) g_row = calloc(NROW, sizeof *g_row);
    if (g_row) memset(g_row, 0, NROW * sizeof *g_row);
    memset(&g_tot, 0, sizeof g_tot); g_gap_ms = g_reopen_ms = 0; g_reopen = g_openings = g_frames = 0;
    void vka_acct_keys_reset(void); vka_acct_keys_reset();
    void vka_acct_kgsl_start(void); vka_acct_kgsl_start();   // the window's start for the KGSL counters
}
void vka_acct_frame_begin(void) { g_prev_pass[0] = 0; g_prev_kind = 0; g_frames++; }
void vka_acct_gap(double ms) { g_gap_ms += ms; }
static void row_add(row_t *r, uint32_t mi, int pass, const char *key) {
    if (mi >= 1 && g_hok[mi - 1]) { for (uint32_t k = 0; k < g_nc; k++) r->hw[k] += g_hv[(size_t)(mi - 1) * NC + k]; r->hwn++; }
    if (mi >= 1 && g_sok[mi - 1]) { for (int k = 0; k < NST; k++) r->st[k] += g_sv[mi - 1][k]; r->stn++; }
    const asks_t *a = &g_ask[mi]; r->a.gvert += a->gvert; r->a.gdraw += a->gdraw; r->a.mdraw += a->mdraw; r->a.mwork += a->mwork; r->a.cdisp += a->cdisp; r->a.cwg += a->cwg;
    unsigned w, h, l; if (pass && key && sscanf(key, "%ux%ux%u", &w, &h, &l) == 3) r->area += (double)w * h * (l ? l : 1);
}
// One step of a profiled frame, in GPU order: the row it went to, the mark that ends it, its kind ('p' pass ...) and key, its time
void vka_acct_step(int row, uint32_t mi, char kind, const char *key, double ms) {
    if (!vka_acct_on() || !g_row || !g_ask || mi >= NQ) return;
    if (row >= 0 && row < NROW) row_add(&g_row[row], mi, kind == 'p', key);
    row_add(&g_tot, mi, kind == 'p', key);
    if (kind == 'p') {
        g_openings++;
        char k[64]; snprintf(k, sizeof k, "%s", key ? key : "");   // (the whole shape: size, layers and attachments)
        if (g_prev_kind && !strcmp(k, g_prev_pass)) { g_reopen++; g_reopen_ms += ms; if (row >= 0 && row < NROW) { g_row[row].reopen++; g_row[row].reopen_ms += ms; } }
        snprintf(g_prev_pass, sizeof g_prev_pass, "%s", k); g_prev_kind = 1;
    }
}

// ---- Shaders: guest length, SPIR-V by kind, the driver's count, GPU time
enum { C_ADDR, C_SSBO, C_UBO, C_PUSH, C_PRIV, C_SHARED, C_IO, C_DESC, C_TEX, C_FLOW, C_SEL, C_CMP, C_NAN, C_CONV, C_CAST, C_FALU, C_IALU, C_COMP, C_EXT, C_DERIV, C_GROUP, C_BAR, C_CALL, C_OTHER, C_N };
static const char *const g_cname[C_N] = {"address math", "storage-buffer memory", "constant-buffer loads", "push constants", "register arrays / locals", "shared memory",
    "inputs / outputs", "descriptor loads", "texture", "flow", "selects", "compares / predicates", "NaN-exact forms", "conversions", "bitcasts", "float ALU", "integer ALU",
    "composites / swizzles", "other GLSL.std.450", "derivatives", "subgroup", "barriers", "calls", "other"};
typedef struct {
    uint64_t key; uint32_t guest, guest_slots, guest_nops, guest_exits; uint32_t spv, nmod, cat[C_N], kills;
    int ir3[2]; int ir3_nop[2], ir3_mov[2], ir3_cov[2], ir3_ss[2], ir3_sy[2], ir3_waves[2], ir3_regs[2], ir3_cyc[2]; char ir3_stage[2][8];
    double ms_split, over_split, ms_c; uint64_t n_split, n_c;
} shkey_t;
static shkey_t *g_key; static int g_nkey; static pthread_mutex_t g_kmu = PTHREAD_MUTEX_INITIALIZER; static uint64_t g_split_frames;
static shkey_t *key_get(uint64_t key) {   // under g_kmu
    if (!key) return NULL;
    if (!g_key) { g_key = calloc(NKEY, sizeof *g_key); if (!g_key) return NULL; }
    for (int i = 0; i < g_nkey; i++) if (g_key[i].key == key) return &g_key[i];
    if (g_nkey == NKEY) return NULL;
    shkey_t *k = &g_key[g_nkey++]; memset(k, 0, sizeof *k); k->key = key; k->ir3[0] = k->ir3[1] = -1; return k;
}
void vka_acct_keys_reset(void) {   // the shaders' times are the window's
    pthread_mutex_lock(&g_kmu);
    for (int i = 0; i < g_nkey; i++) { g_key[i].ms_split = g_key[i].over_split = g_key[i].ms_c = 0; g_key[i].n_split = g_key[i].n_c = 0; }
    g_split_frames = 0;
    pthread_mutex_unlock(&g_kmu);
}
// hle_nvn.c keys_hash: the guest code of a shader key (Ampere: 16-byte instruction slots; opcode in the low 12 bits: NOP 0x918, EXIT 0x94d)
void nvn_acct_guest(const uint8_t k8[8], const void *code, uint32_t n) {
    if (!vka_acct_on() || !code || n < 16) return;
    uint64_t key = 0; for (int i = 0; i < 8; i++) key = key << 8 | k8[i];
    pthread_mutex_lock(&g_kmu);
    shkey_t *k = key_get(key);
    if (k && !k->guest_slots) {
        const uint8_t *c = code; uint32_t slots = n / 16, nops = 0, exits = 0, zero = 0;
        for (uint32_t s = 0; s < slots; s++) {
            uint64_t lo; memcpy(&lo, c + 16 * (size_t)s, 8); uint64_t hi; memcpy(&hi, c + 16 * (size_t)s + 8, 8);
            unsigned op = (unsigned)(lo & 0xfff);
            if (!lo && !hi) zero++; else if (op == 0x918) nops++; else if (op == 0x94d) exits++;
        }
        k->guest_slots = slots; k->guest_nops = nops + zero; k->guest_exits = exits; k->guest = slots - nops - zero;
    }
    pthread_mutex_unlock(&g_kmu);
}
// vka_shstats.c: a module of a library shader (its key), before the driver compiles it
void vka_acct_spv(uint64_t key, const uint32_t *w, size_t nw) {
    if (!vka_acct_on() || !key || nw < 5 || w[0] != 0x07230203) return;
    uint32_t bound = w[3]; if (!bound || bound > (1u << 22)) return;
    uint8_t *sc = calloc(bound, 1); uint32_t *def = calloc(bound, sizeof *def); uint8_t *addr = calloc(bound, 1); uint16_t *op = calloc(bound, sizeof *op);
    if (!sc || !def || !addr || !op) { free(sc); free(def); free(addr); free(op); return; }
    memset(sc, 0xff, bound);
    uint32_t glsl = 0; uint32_t cat[C_N] = {0}; uint32_t total = 0, kills = 0;
    // pass 1: storage classes of pointer types and pointer values, definitions
    for (size_t i = 5; i < nw;) {
        uint32_t wc = w[i] >> 16, o = w[i] & 0xffff; if (!wc || i + wc > nw) break;
        if (o == 11 && wc >= 3 && !strncmp((const char *)&w[i + 2], "GLSL.std.450", 12)) glsl = w[i + 1];
        else if (o == 32 && wc >= 4 && w[i + 1] < bound) sc[w[i + 1]] = (uint8_t)(w[i + 2] < 255 ? w[i + 2] : 254);   // OpTypePointer: id, storage class
        else if (o == 59 && wc >= 4 && w[i + 2] < bound) sc[w[i + 2]] = (uint8_t)(w[i + 3] < 255 ? w[i + 3] : 254);   // OpVariable
        else if ((o == 65 || o == 66 || o == 67 || o == 70) && wc >= 4 && w[i + 2] < bound && w[i + 1] < bound) sc[w[i + 2]] = sc[w[i + 1]];   // access chains: their result type's class
        // results: most instructions with a result type have it at i+2
        int nores = o == 62 || o == 63 || o == 64 || (o >= 71 && o <= 75) || o == 224 || o == 225 || o == 228 || (o >= 246 && o <= 257) || o == 99 || o == 332 || o == 4416 || o == 5380 || o >= 5632;
        if (wc >= 3 && w[i + 2] < bound && o != 32 && o != 59 && o >= 60 && !nores) { def[w[i + 2]] = (uint32_t)i; op[w[i + 2]] = (uint16_t)o; }
        i += wc;
    }
    // pass 2: address math: integer work that feeds an access chain index (to a fixed point, a few sweeps)
    for (size_t i = 5; i < nw;) { uint32_t wc = w[i] >> 16, o = w[i] & 0xffff; if (!wc || i + wc > nw) break;
        if ((o == 65 || o == 66) && wc >= 5) for (uint32_t a = 4; a < wc; a++) if (w[i + a] < bound) addr[w[i + a]] = 1;
        if (o == 67 && wc >= 5) for (uint32_t a = 4; a < wc; a++) if (w[i + a] < bound) addr[w[i + a]] = 1;
        i += wc; }
    for (int sweep = 0; sweep < 6; sweep++) {
        int changed = 0;
        for (uint32_t id = 1; id < bound; id++) {
            if (!addr[id] || !def[id]) continue;
            uint32_t o = op[id]; size_t i = def[id]; uint32_t wc = w[i] >> 16;
            int intop = (o >= 126 && o <= 139) || (o >= 194 && o <= 205) || o == 124 || o == 113 || o == 114 || o == 169 || o == 81 || o == 245;
            if (!intop) continue;
            for (uint32_t a = 3; a < wc; a++) { uint32_t u = w[i + a]; if (u < bound && def[u] && !addr[u]) { addr[u] = 1; changed = 1; } }
        }
        if (!changed) break;
    }
    // pass 3: the function bodies by kind
    int in_fn = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t wc = w[i] >> 16, o = w[i] & 0xffff; if (!wc || i + wc > nw) break;
        if (o == 54) { in_fn = 1; i += wc; continue; } if (o == 56) { in_fn = 0; i += wc; continue; }
        if (!in_fn || o == 248 || o == 55 || o == 59 || o == 8 || o == 317 || o == 246 || o == 247) { i += wc; continue; }   // labels, parameters, variables, lines, merges
        int c = C_OTHER; uint32_t res = wc >= 3 ? w[i + 2] : 0;
        if ((o == 61 || o == 62 || o == 63 || (o >= 227 && o <= 242))) {   // loads, stores, copies, atomics: by the pointer's class
            uint32_t p = o == 61 ? w[i + 3] : o == 62 || o == 63 ? w[i + 1] : w[i + 3];
            uint8_t s = p < bound ? sc[p] : 255;
            c = s == 12 || s == 254 ? C_SSBO : s == 2 ? C_UBO : s == 9 ? C_PUSH : (s == 6 || s == 7) ? C_PRIV : s == 4 ? C_SHARED : (s == 1 || s == 3) ? C_IO : s == 0 ? C_DESC : C_OTHER;   // (254: PhysicalStorageBuffer, clamped)
        } else if (o >= 65 && o <= 70) c = C_ADDR;
        else if ((o >= 86 && o <= 107) || (o >= 305 && o <= 320)) c = C_TEX;
        else if (o == 249 || o == 250 || o == 251 || o == 245 || o == 252 || o == 253 || o == 254 || o == 255 || o == 4416 || o == 5380) c = C_FLOW;
        else if (o == 57) c = C_CALL;
        else if (o == 169) c = res < bound && addr[res] ? C_ADDR : C_SEL;
        else if ((o >= 164 && o <= 168) || o == 154 || o == 155 || (o >= 170 && o <= 191)) c = C_CMP;
        else if (o == 156 || o == 157) c = C_NAN;
        else if (o >= 109 && o <= 116) c = res < bound && addr[res] ? C_ADDR : C_CONV;
        else if (o == 124) c = res < bound && addr[res] ? C_ADDR : C_CAST;
        else if (o == 127 || o == 129 || o == 131 || o == 133 || o == 136 || o == 140 || o == 141 || (o >= 142 && o <= 148)) c = C_FALU;
        else if ((o >= 126 && o <= 139) || (o >= 149 && o <= 152) || (o >= 194 && o <= 205)) c = res < bound && addr[res] ? C_ADDR : C_IALU;
        else if ((o >= 77 && o <= 84) || o == 400) c = C_COMP;
        else if (o == 12 && wc >= 5) { uint32_t n = w[i + 4]; c = w[i + 3] == glsl && (n == 79 || n == 80 || n == 81) ? C_NAN : w[i + 3] == glsl && (n == 50 || (n >= 37 && n <= 45)) ? C_FALU : C_EXT; }
        else if (o >= 207 && o <= 215) c = C_DERIV;
        else if ((o >= 333 && o <= 366) || (o >= 4421 && o <= 4432)) c = C_GROUP;
        else if (o == 224 || o == 225) c = C_BAR;
        if (o == 252 || o == 4416 || o == 5380) kills++;
        cat[c]++; total++;
        i += wc;
    }
    free(sc); free(def); free(addr); free(op);
    pthread_mutex_lock(&g_kmu);
    shkey_t *k = key_get(key);
    if (k) { k->nmod++; if (kills > k->kills) k->kills = kills; if (!k->spv || total > k->spv) { k->spv = total; memcpy(k->cat, cat, sizeof cat); } }   // (of the key's modules, the longest: the main one; helpers are short)
    pthread_mutex_unlock(&g_kmu);
}
// vka_shstats.c: the driver's statistics of one executable of a stage of this key
void vka_acct_ir3(uint64_t key, const char *stage, const VkPipelineExecutableStatisticKHR *s, uint32_t ns) {
    if (!vka_acct_on() || !key) return;
    int fs = stage && (ci_has(stage, "frag") || !strcasecmp(stage, "FS")); int slot = fs ? 1 : 0;
    pthread_mutex_lock(&g_kmu);
    shkey_t *k = key_get(key);
    if (k && k->ir3[slot] < 0) {
        snprintf(k->ir3_stage[slot], sizeof k->ir3_stage[0], "%s", stage ? stage : "?");
        k->ir3_nop[slot] = k->ir3_mov[slot] = k->ir3_cov[slot] = k->ir3_ss[slot] = k->ir3_sy[slot] = k->ir3_waves[slot] = k->ir3_regs[slot] = k->ir3_cyc[slot] = -1;
        for (uint32_t j = 0; j < ns; j++) {
            int64_t v = s[j].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR ? s[j].value.i64 : s[j].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR ? (int64_t)s[j].value.u64 :
                        s[j].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR ? (int64_t)s[j].value.f64 : (int64_t)s[j].value.b32;
            const char *n = s[j].name;
            if (ci_eq(n, "Instruction Count")) k->ir3[slot] = (int)v;
            else if (ci_has(n, "nop")) k->ir3_nop[slot] = (int)v;
            else if (ci_has(n, "mov count")) k->ir3_mov[slot] = (int)v;
            else if (ci_has(n, "cov count")) k->ir3_cov[slot] = (int)v;
            else if (ci_has(n, "ss sync")) k->ir3_ss[slot] = (int)v;
            else if (ci_has(n, "sy sync")) k->ir3_sy[slot] = (int)v;
            else if (ci_has(n, "max waves")) k->ir3_waves[slot] = (int)v;
            else if (ci_eq(n, "Registers used")) k->ir3_regs[slot] = (int)v;
            else if (ci_has(n, "estimated cycles")) k->ir3_cyc[slot] = (int)v;
        }
        if (k->ir3[slot] < 0) k->ir3[slot] = 0;
    }
    pthread_mutex_unlock(&g_kmu);
}
// vka_gprof.c: GPU time of a pixel shader in a split frame (ms, and above the step floor), of a compute shader in any profiled frame
void vka_acct_split_frame(void) { if (vka_acct_on()) g_split_frames++; }
void vka_acct_key_ms(char k, uint64_t key, double ms, double over) {
    if (!vka_acct_on()) return;
    pthread_mutex_lock(&g_kmu);
    shkey_t *e = key_get(key);
    if (e) { if (k == 'c') { e->ms_c += ms; e->n_c++; } else { e->ms_split += ms; e->over_split += over; e->n_split++; } }
    pthread_mutex_unlock(&g_kmu);
}

// ---- Fragments by pixel shader, from split frames (one draw a step): which draws make the overdraw, with their depth state and whether the shader can discard
enum { NFR = 2048 };
typedef struct { uint64_t pkey; uint32_t area; uint8_t dt, dw, dc, memu; double frags, prims, ms; uint64_t draws; } frag_t;
static frag_t *g_fr; static int g_nfr; static uint64_t g_fr_frames;
void vka_acct_frag_frame(void) { if (vka_acct_on()) g_fr_frames++; }
void vka_acct_frag(uint64_t pkey, uint32_t mi, const char *shape, double ms) {   // vka_gprof.c split_report: a step of one draw
    if (!vka_acct_on() || !g_ask || mi < 1 || mi >= NQ || !g_sok[mi - 1]) return;
    if (!g_fr) { g_fr = calloc(NFR, sizeof *g_fr); if (!g_fr) return; }
    unsigned w = 0, h = 0, l = 0; uint32_t area = shape && sscanf(shape, "%ux%ux%u", &w, &h, &l) == 3 ? w * h * (l ? l : 1) : 0;
    const asks_t *a = &g_ask[mi];
    int i = 0; while (i < g_nfr && !(g_fr[i].pkey == pkey && g_fr[i].area == area && g_fr[i].dt == a->dt && g_fr[i].dw == a->dw && g_fr[i].dc == a->dc && g_fr[i].memu == a->memu)) i++;
    if (i == g_nfr) { if (g_nfr == NFR) return; g_fr[g_nfr++] = (frag_t){pkey, area, a->dt, a->dw, a->dc, a->memu, 0, 0, 0, 0}; }
    g_fr[i].frags += (double)g_sv[mi - 1][5]; g_fr[i].prims += (double)g_sv[mi - 1][4]; g_fr[i].ms += ms; g_fr[i].draws++;
}
static int fr_by(const void *x, const void *y) { double d = ((const frag_t *)y)->frags - ((const frag_t *)x)->frags; return d > 0 ? 1 : d < 0 ? -1 : 0; }
static void frag_print(const char *label) {
    if (!g_fr || !g_nfr || !g_fr_frames) return;
    double nf = (double)g_fr_frames, tot = 0, disc = 0, eq = 0, wr = 0, memu = 0; static const char *const cmp[8] = {"never", "<", "==", "<=", ">", "!=", ">=", "always"};
    qsort(g_fr, (size_t)g_nfr, sizeof *g_fr, fr_by);
    pthread_mutex_lock(&g_kmu);
    for (int i = 0; i < g_nfr; i++) { const frag_t *f = &g_fr[i]; shkey_t *k = key_get(f->pkey); int kill = k && k->kills;
        tot += f->frags; if (kill) disc += f->frags; if (f->dt && f->dc == 2) eq += f->frags; if (f->dt && f->dw) wr += f->frags; if (f->memu) memu += f->frags; }
    VLOG("acct frags %s: %.0f split frames; fragment invocations a frame %.0f: in draws whose pixel shader can discard %.0f (%.0f %%), with depth EQUAL %.0f (%.0f %%), writing depth %.0f (%.0f %%), "
         "drawn through compute (mesh emulation) %.0f (%.0f %%)", label, nf, tot / nf, disc / nf, tot > 0 ? 100 * disc / tot : 0, eq / nf, tot > 0 ? 100 * eq / tot : 0, wr / nf, tot > 0 ? 100 * wr / tot : 0,
         memu / nf, tot > 0 ? 100 * memu / tot : 0);
    for (int i = 0; i < g_nfr && i < 30; i++) {
        const frag_t *f = &g_fr[i]; shkey_t *k = key_get(f->pkey);
        VLOG("acct frags %s: #%d pixel %016llx on %u px: %.0f fragments a frame (%.1f %%, %.2f a target pixel), %.1f draws, %.0f primitives, %.3f ms; depth %s%s%s; %s%s", label, i + 1,
             (unsigned long long)f->pkey, f->area, f->frags / nf, tot > 0 ? 100 * f->frags / tot : 0, f->area ? f->frags / nf / f->area : 0, f->draws / nf, f->prims / nf, f->ms / nf,
             f->dt ? "test " : "off", f->dt ? cmp[f->dc & 7] : "", f->dt && f->dw ? " write" : "", k && k->kills ? "can discard" : "no discard", f->memu ? ", drawn through compute" : "");
    }
    pthread_mutex_unlock(&g_kmu);
    g_nfr = 0; g_fr_frames = 0;
}

// ---- Images and Adreno's UBWC compression (DM_VK_ACCT). Turnip keeps a compression metadata plane beside an image it compresses; an image's memory size is told by
// vkGetDeviceImageMemoryRequirements for its create info as made and for a clean one (sampled, transfer and the attachment use it has; no storage, no mutable format,
// no format list, no alias, no sparse): when the clean one needs more memory, the image as made lost the metadata (no UBWC), and the line says which of its flags differ.
// Every summary window: the live images' MB with and without, by reason, and the largest without
enum { NIMG = 1 << 14 };
typedef struct { uint64_t h; uint64_t bytes; uint32_t fmt, w, hgt, layers, levels, usage, flags, nlist; uint8_t lost, rt; } img_t;
static img_t *g_img; static pthread_mutex_t g_imu = PTHREAD_MUTEX_INITIALIZER;
static PFN_vkCreateImage g_img_ci; static PFN_vkDestroyImage g_img_di; static PFN_vkGetDeviceImageMemoryRequirements g_dimr;
static size_t islot(uint64_t h) { return (size_t)((h * 0x9E3779B97F4A7C15ull) >> 40) & (NIMG - 1); }
static VkResult VKAPI_CALL acct_ci(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *img) {
    VkResult r = g_img_ci(d, ci, a, img);
    if (r || !*img || ci->tiling != VK_IMAGE_TILING_OPTIMAL) return r;
    VkDeviceImageMemoryRequirements q = {VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = ci};
    VkMemoryRequirements2 m1 = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2}, m2 = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    g_dimr(d, &q, &m1);
    VkImageCreateInfo c = *ci; c.pNext = NULL;
    c.flags &= ~(VkImageCreateFlags)(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT | VK_IMAGE_CREATE_ALIAS_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT |
                                      VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT);
    c.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT; if (!c.usage) c.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    q.pCreateInfo = &c; g_dimr(d, &q, &m2);
    uint32_t nl = 0; for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext) if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) nl = ((const VkImageFormatListCreateInfo *)p)->viewFormatCount;
    img_t e = {(uint64_t)(uintptr_t)*img, m1.memoryRequirements.size, (uint32_t)ci->format, ci->extent.width, ci->extent.height, ci->arrayLayers, ci->mipLevels, ci->usage, ci->flags, nl,
               (uint8_t)(m2.memoryRequirements.size > m1.memoryRequirements.size), (uint8_t)((ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0)};
    pthread_mutex_lock(&g_imu);
    if (g_img) { size_t i = islot(e.h); for (size_t k = 0; k < NIMG && g_img[i].h && g_img[i].h != ~0ull; k++) i = (i + 1) & (NIMG - 1); g_img[i] = e; }
    pthread_mutex_unlock(&g_imu);
    return r;
}
static void VKAPI_CALL acct_di(VkDevice d, VkImage img, const VkAllocationCallbacks *a) {
    uint64_t h = (uint64_t)(uintptr_t)img;
    pthread_mutex_lock(&g_imu);
    if (g_img && h) for (size_t i = islot(h), k = 0; k < NIMG && g_img[i].h; i = (i + 1) & (NIMG - 1), k++) if (g_img[i].h == h) { g_img[i].h = ~0ull; break; }
    pthread_mutex_unlock(&g_imu);
    g_img_di(d, img, a);
}
static void img_hook(void) {
    g_dimr = (PFN_vkGetDeviceImageMemoryRequirements)vk.vkGetDeviceProcAddr(V.dev, "vkGetDeviceImageMemoryRequirements");
    if (!g_dimr) g_dimr = (PFN_vkGetDeviceImageMemoryRequirements)vk.vkGetDeviceProcAddr(V.dev, "vkGetDeviceImageMemoryRequirementsKHR");
    if (!g_dimr || !vk.vkCreateImage || !vk.vkDestroyImage || !(g_img = calloc(NIMG, sizeof *g_img))) { VLOG("acct: no image audit (no vkGetDeviceImageMemoryRequirements)"); return; }
    g_img_ci = vk.vkCreateImage; vk.vkCreateImage = acct_ci; g_img_di = vk.vkDestroyImage; vk.vkDestroyImage = acct_di;
}
static int img_by(const void *x, const void *y) { const img_t *a = x, *b = y; return a->bytes < b->bytes ? 1 : a->bytes > b->bytes ? -1 : 0; }
static void img_print(const char *label) {
    if (!g_img) return;
    static img_t lost[NIMG]; int nl = 0; double mb_ok = 0, mb_lost = 0, rt_ok = 0, rt_lost = 0; uint64_t n_ok = 0, n_lost = 0, why[6] = {0}; double whymb[6] = {0};
    pthread_mutex_lock(&g_imu);
    for (size_t i = 0; i < NIMG; i++) { const img_t *e = &g_img[i]; if (!e->h || e->h == ~0ull) continue;
        double mb = e->bytes / 1048576.0;
        if (!e->lost) { mb_ok += mb; n_ok++; if (e->rt) rt_ok += mb; continue; }
        mb_lost += mb; n_lost++; if (e->rt) rt_lost += mb; lost[nl++] = *e;
        int w = (e->usage & VK_IMAGE_USAGE_STORAGE_BIT) ? 0 : (e->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && !e->nlist ? 1 : (e->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) ? 2 :
                (e->flags & VK_IMAGE_CREATE_ALIAS_BIT) ? 3 : (e->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) ? 4 : 5;
        why[w]++; whymb[w] += mb; }
    pthread_mutex_unlock(&g_imu);
    VLOG("acct ubwc %s: live optimal-tiling images: %llu with the compression metadata (%.0f MB, %.0f MB of them attachments), %llu without it where a clean create info has it (%.0f MB, %.0f MB attachments); "
         "without, by first differing flag: storage use %llu (%.0f MB), mutable format without a list %llu (%.0f MB), a format list %llu (%.0f MB), alias %llu (%.0f MB), sparse %llu (%.0f MB), other %llu (%.0f MB)",
         label, (unsigned long long)n_ok, mb_ok, rt_ok, (unsigned long long)n_lost, mb_lost, rt_lost, (unsigned long long)why[0], whymb[0], (unsigned long long)why[1], whymb[1],
         (unsigned long long)why[2], whymb[2], (unsigned long long)why[3], whymb[3], (unsigned long long)why[4], whymb[4], (unsigned long long)why[5], whymb[5]);
    qsort(lost, (size_t)nl, sizeof *lost, img_by);
    char l[1600]; size_t o = 0; l[0] = 0;
    for (int i = 0; i < nl && i < 14 && o < sizeof l; i++)
        o += (size_t)snprintf(l + o, sizeof l - o, " VkFormat %u %ux%u x%u l%u %.1f MB usage %#x flags %#x list %u;", lost[i].fmt, lost[i].w, lost[i].hgt, lost[i].layers, lost[i].levels,
                              lost[i].bytes / 1048576.0, lost[i].usage, lost[i].flags, lost[i].nlist);
    if (nl) VLOG("acct ubwc %s: largest without:%s", label, l);
}

// ---- KGSL's own counters: when the driver has no VK_KHR_performance_query (Turnip on KGSL: not even with TU_DEBUG=perfc), the kernel's perfcounter ioctls
// reserve hardware counters for this process and read them from the CPU: whole-GPU counts over each summary window (not per step). DM_VK_ACCT_KGSL=<group>:<countable>[:<name>],...
// (default below: a6xx-layout countable numbers, not verified on a7xx; the line says "unverified") or 0 = off. Group IDs: msm_kgsl.h KGSL_PERFCOUNTER_GROUP_*
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
struct acct_kpc_get { unsigned int groupid, countable, offset, offset_hi, pad; };
struct acct_kpc_query { unsigned int groupid; unsigned int *countables; unsigned int count, max_counters, pad[2]; };
struct acct_kpc_rg { unsigned int groupid, countable; unsigned long long value; };
struct acct_kpc_read { struct acct_kpc_rg *reads; unsigned int count, pad[2]; };
#define ACCT_KPC_GET _IOWR(0x09, 0x38, struct acct_kpc_get)
#define ACCT_KPC_QUERY _IOWR(0x09, 0x3A, struct acct_kpc_query)
#define ACCT_KPC_READ _IOWR(0x09, 0x3B, struct acct_kpc_read)
enum { NK_ = 48 };
static int g_kfd = -2; static int g_nk; static struct acct_kpc_rg g_kr[NK_]; static char g_kn[NK_][40]; static unsigned long long g_k0[NK_]; static uint64_t g_kt0;
static const char *const g_def_kgsl =   // a7xx countables (Mesa 26.1 freedreno perfcounter tables)
    "0:0:CP_ALWAYS_COUNT,1:0:RBBM_ALWAYS_COUNT,1:6:RBBM_STATUS_MASKED,"
    "10:0:SP_BUSY_CYCLES,10:1:SP_ALU_WORKING_CYCLES,10:2:SP_EFU_WORKING_CYCLES,10:3:SP_STALL_CYCLES_VPC,10:4:SP_STALL_CYCLES_TP,10:5:SP_STALL_CYCLES_UCHE,"
    "10:6:SP_STALL_CYCLES_RB,10:7:SP_NON_EXECUTION_CYCLES,10:19:SP_WAVE_NOP_CYCLES,10:20:SP_WAVE_WAIT_CYCLES,10:24:SP_WAVE_LONG_SYNC_CYCLES,10:25:SP_WAVE_SHORT_SYNC_CYCLES,"
    "10:40:SP_FS_STAGE_FULL_ALU_INSTRUCTIONS,10:44:SP_FS_INSTRUCTIONS,10:37:SP_FS_STAGE_TEX_INSTRUCTIONS,"
    "9:0:TP_BUSY_CYCLES,9:6:TP_L1_CACHELINE_REQUESTS,9:7:TP_L1_CACHELINE_MISSES,9:10:TP_OUTPUT_PIXELS,"
    "8:0:UCHE_BUSY_CYCLES,8:1:UCHE_STALL_CYCLES_ARBITER,8:27:UCHE_VBIF_READ_BEATS_CH0,8:28:UCHE_VBIF_READ_BEATS_CH1,8:52:UCHE_VBIF_WRITE_BEATS_CH0,8:53:UCHE_VBIF_WRITE_BEATS_CH1,"
    "11:0:RB_BUSY_CYCLES,11:13:RB_Z_WRITE,11:15:RB_C_WRITE,11:17:RB_Z_PASS,11:18:RB_Z_FAIL,25:0:LRZ_BUSY_CYCLES,25:17:LRZ_TOTAL_PIXEL,25:18:LRZ_VISIBLE_PIXEL_AFTER_LRZ,"
    "3:0:VFD_BUSY_CYCLES,2:0:PC_BUSY_CYCLES,7:0:RAS_BUSY_CYCLES";
static int kioc(unsigned long req, void *arg) { int r; do r = ioctl(g_kfd, req, arg); while (r < 0 && (errno == EINTR || errno == EAGAIN)); return r < 0 ? -errno : 0; }
static void kgsl_init(void) {
    if (g_kfd != -2) return;
    g_kfd = -1;
    char *lst = calloc(1, 2048); if (!lst) return;
    if (!vka_env_str("DM_VK_ACCT_KGSL", lst, 2048) || !strcmp(lst, "1")) snprintf(lst, 2048, "%s", g_def_kgsl);
    if (!strcmp(lst, "0")) { free(lst); return; }
    g_kfd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    if (g_kfd < 0) { VLOG("acct kgsl: /dev/kgsl-3d0 not opened (%d)", errno); free(lst); return; }
    // the groups' counters (how many there are, which countables are taken now)
    char ql[900]; size_t qn = 0; ql[0] = 0;
    for (unsigned g = 0; g < 0x2c && qn < sizeof ql; g++) {
        struct acct_kpc_query q = {g, NULL, 0, 0, {0}};
        if (kioc(ACCT_KPC_QUERY, &q)) continue;
        qn += (size_t)snprintf(ql + qn, sizeof ql - qn, " %u:%u", g, q.max_counters);
    }
    VLOG("acct kgsl: counters a group (group:counters):%s", qn ? ql : " none (the query is refused)");
    char bad[900]; size_t bn = 0; bad[0] = 0;
    for (char *t = strtok(lst, ","); t && g_nk < NK_; t = strtok(NULL, ",")) {
        unsigned g, c; char nm[40] = ""; if (sscanf(t, "%u:%u:%39s", &g, &c, nm) < 2) continue;
        struct acct_kpc_get gt = {g, c, 0, 0, 0}; int r = kioc(ACCT_KPC_GET, &gt);
        if (r) { if (bn < sizeof bad) bn += (size_t)snprintf(bad + bn, sizeof bad - bn, " %u:%u %s (%d);", g, c, nm, r); continue; }
        g_kr[g_nk] = (struct acct_kpc_rg){g, c, 0}; snprintf(g_kn[g_nk], sizeof g_kn[0], "%s", nm[0] ? nm : t); g_nk++;
    }
    free(lst);
    VLOG("acct kgsl: %d counters reserved (a7xx countables from Mesa 26.1's freedreno tables)%s%s", g_nk, bn ? "; refused:" : "", bad);
    if (!g_nk) { close(g_kfd); g_kfd = -1; }
}
static int g_kerr[NK_];   // per counter: the last read's error (a read of all at once fails when one is refused: read one by one then)
static int kgsl_read(unsigned long long *v) {
    struct acct_kpc_rg r[NK_]; memcpy(r, g_kr, sizeof r);
    struct acct_kpc_read rd = {r, (unsigned)g_nk, {0}};
    if (!kioc(ACCT_KPC_READ, &rd)) { for (int i = 0; i < g_nk; i++) { v[i] = r[i].value; g_kerr[i] = 0; } return 1; }
    int ok = 0;
    for (int i = 0; i < g_nk; i++) { struct acct_kpc_rg one = g_kr[i]; struct acct_kpc_read r1 = {&one, 1, {0}}; g_kerr[i] = kioc(ACCT_KPC_READ, &r1); v[i] = g_kerr[i] ? 0 : one.value; ok += !g_kerr[i]; }
    return ok;
}
uint64_t now_ns(void);
static void kgsl_window(const char *label, double wall_ms) {   // the window's deltas, then a new window
    kgsl_init();
    if (g_kfd < 0 || !g_nk) return;
    unsigned long long v[NK_]; uint64_t t = now_ns();
    if (!kgsl_read(v)) { static int once; if (!once++) { char e[300]; size_t en = 0; for (int i = 0; i < g_nk && en < sizeof e; i++) en += (size_t)snprintf(e + en, sizeof e - en, " %d", g_kerr[i]); VLOG("acct kgsl: every read refused (errors by counter:%s)", e); } for (int i = 0; i < g_nk; i++) g_kerr[i] = 0; close(g_kfd); g_kfd = -1; g_nk = 0; VLOG("acct kgsl: counters given back (the kernel lets this process reserve them but not read them)"); return; }
    if (g_kt0 && wall_ms > 0) {
        double s = (t - g_kt0) / 1e9, frames = s * 1000 / wall_ms; char line[1800]; size_t n = 0; line[0] = 0;
        double d[NK_]; for (int i = 0; i < g_nk; i++) d[i] = (double)(v[i] - g_k0[i]);
#define kix(nm) ({ int r_ = -1; for (int i_ = 0; i_ < g_nk; i_++) if (!strcmp(g_kn[i_], nm)) { r_ = i_; break; } r_; })
        for (int i = 0; i < g_nk && n < sizeof line; i++) n += g_kerr[i] ? (size_t)snprintf(line + n, sizeof line - n, " %s refused (%d);", g_kn[i], g_kerr[i]) : (size_t)snprintf(line + n, sizeof line - n, " %s %.4g/frame (%.4g/s);", g_kn[i], d[i] / frames, d[i] / s);
        VLOG("acct kgsl %s: %.1f s, %.0f frames (whole GPU, all work in the window):%s", label, s, frames, line);
        int al = -1, sb = -1, alu = -1, tp = -1, uc = -1, ne = -1, rbm = -1, l1r = -1, l1m = -1, wc = -1, wcc = -1;
        for (int i = 0; i < g_nk; i++) { const char *x = g_kn[i];
            if (!strcmp(x, "RBBM_ALWAYS_COUNT") || (al < 0 && !strcmp(x, "CP_ALWAYS_COUNT"))) al = i; else if (!strcmp(x, "SP_BUSY_CYCLES")) sb = i; else if (!strcmp(x, "SP_ALU_WORKING_CYCLES")) alu = i;
            else if (!strcmp(x, "SP_STALL_CYCLES_TP")) tp = i; else if (!strcmp(x, "SP_STALL_CYCLES_UCHE")) uc = i; else if (!strcmp(x, "SP_NON_EXECUTION_CYCLES")) ne = i;
            else if (!strcmp(x, "RBBM_STATUS_MASKED")) rbm = i; else if (!strcmp(x, "TP_L1_CACHELINE_REQUESTS")) l1r = i; else if (!strcmp(x, "TP_L1_CACHELINE_MISSES")) l1m = i;
            else if (!strcmp(x, "SP_WAVE_CONTEXTS")) wc = i; else if (!strcmp(x, "SP_WAVE_CONTEXT_CYCLES")) wcc = i; }
#define PCT(a, b) ((a) >= 0 && (b) >= 0 && d[b] > 0 ? 100.0 * d[a] / d[b] : -1)
        VLOG("acct kgsl %s: ratios: always-count clock %.0f MHz; GPU busy (RBBM_STATUS_MASKED) %.1f %% of cycles; SP busy %.1f %% of cycles; of SP busy: ALU working %.1f %%, texture stall %.1f %%, memory stall %.1f %%, "
             "non-execution %.1f %%; texture L1 miss %.1f %%; average wave contexts resident %.2f", label, al >= 0 ? d[al] / s / 1e6 : -1, PCT(rbm, al), PCT(sb, al), PCT(alu, sb), PCT(tp, sb), PCT(uc, sb), PCT(ne, sb),
             PCT(l1m, l1r), wcc >= 0 && sb >= 0 && d[sb] > 0 ? d[wcc] / d[sb] : -1);
        { int lt = kix("LRZ_TOTAL_PIXEL"), lv = kix("LRZ_VISIBLE_PIXEL_AFTER_LRZ"), zp = kix("RB_Z_PASS"), zf = kix("RB_Z_FAIL"), r0 = kix("UCHE_VBIF_READ_BEATS_CH0"), r1 = kix("UCHE_VBIF_READ_BEATS_CH1"),
              w0 = kix("UCHE_VBIF_WRITE_BEATS_CH0"), w1 = kix("UCHE_VBIF_WRITE_BEATS_CH1"), nop = kix("SP_WAVE_NOP_CYCLES"), wt = kix("SP_WAVE_WAIT_CYCLES"), ls = kix("SP_WAVE_LONG_SYNC_CYCLES"),
              ss = kix("SP_WAVE_SHORT_SYNC_CYCLES"), cw = kix("RB_C_WRITE"), tpo = kix("TP_OUTPUT_PIXELS");
          double rd = (r0 >= 0 ? d[r0] : 0) + (r1 >= 0 ? d[r1] : 0), wr = (w0 >= 0 ? d[w0] : 0) + (w1 >= 0 ? d[w1] : 0);
          VLOG("acct kgsl %s: pixels past LRZ %.1f %% (%.3g of %.3g a frame); Z fail per Z pass %.2f; colour writes %.3g a frame; texels out %.3g a frame; DRAM read %.1f MB, write %.1f MB a frame "
               "(%.2f GB/s; 32-byte beats assumed); wave cycles (of SP busy): NOP %.1f %%, waiting %.1f %%, long sync (memory, texture) %.1f %%, short sync %.1f %%", label,
               PCT(lv, lt), lv >= 0 ? d[lv] / frames : -1, lt >= 0 ? d[lt] / frames : -1, zp >= 0 && zf >= 0 && d[zp] > 0 ? d[zf] / d[zp] : -1, cw >= 0 ? d[cw] / frames : -1,
               tpo >= 0 ? d[tpo] / frames : -1, rd * 32 / frames / 1e6, wr * 32 / frames / 1e6, (rd + wr) * 32 / s / 1e9, PCT(nop, sb), PCT(wt, sb), PCT(ls, sb), PCT(ss, sb)); }
#undef PCT
        (void)wc;
    }
    memcpy(g_k0, v, sizeof g_k0); g_kt0 = t;
}

void vka_acct_kgsl_start(void) { kgsl_window("", 0); }
// ---- The blocks
static int hw_idx(const char *name) { for (uint32_t k = 0; k < g_nc; k++) if (ci_eq(g_cn[k], name)) return (int)k; for (uint32_t k = 0; k < g_nc; k++) if (ci_has(g_cn[k], name)) return (int)k; return -1; }
static const char *short_name(const char *n) { return !strncasecmp(n, "PERF_", 5) ? n + 5 : n; }
static void hw_line(const char *label, const char *what, const row_t *r, double nf, double ms) {
    if (!r->hwn) { VLOG("acct hw %s: %s: no counters read", label, what); return; }
    char line[1800]; size_t n = 0; line[0] = 0;
    for (uint32_t k = 0; k < g_nc && n < sizeof line; k++) n += (size_t)snprintf(line + n, sizeof line - n, " %s=%.4g", short_name(g_cn[k]), r->hw[k] / nf);
    // ratios where both counters are taken
    struct { const char *num, *den, *name; } q[] = {
        {"SP_ALU_WORKING_CYCLES", "SP_BUSY_CYCLES", "ALU busy % of SP busy"}, {"SP_EFU_WORKING_CYCLES", "SP_BUSY_CYCLES", "EFU % of SP busy"},
        {"SP_STALL_CYCLES_TP", "SP_BUSY_CYCLES", "texture stall % of SP busy"}, {"SP_STALL_CYCLES_UCHE", "SP_BUSY_CYCLES", "memory (UCHE) stall % of SP busy"},
        {"SP_STALL_CYCLES_VPC", "SP_BUSY_CYCLES", "varying stall % of SP busy"}, {"SP_STALL_CYCLES_RB", "SP_BUSY_CYCLES", "output (RB) stall % of SP busy"},
        {"SP_NON_EXECUTION_CYCLES", "SP_BUSY_CYCLES", "non-execution % of SP busy"}, {"TP_L1_CACHELINE_MISSES", "TP_L1_CACHELINE_REQUESTS", "texture L1 miss %"},
        {"LRZ_VISIBLE_PIXEL_AFTER_LRZ", "LRZ_TOTAL_PIXEL", "pixels past LRZ %"}, {"RB_Z_FAIL", "RB_Z_PASS", "Z fail per Z pass x100"},
        {"SP_BUSY_CYCLES", "RBBM_STATUS_MASKED", "SP busy % of GPU busy"}, {"RBBM_STATUS_MASKED", "ALWAYS_COUNT", "GPU busy % of cycles"},
    };
    char rl[900]; size_t rn = 0; rl[0] = 0;
    for (size_t i = 0; i < sizeof q / sizeof *q && rn < sizeof rl; i++) { int a = hw_idx(q[i].num), b = hw_idx(q[i].den);
        if (a >= 0 && b >= 0 && r->hw[b] > 0) rn += (size_t)snprintf(rl + rn, sizeof rl - rn, " %s %.1f;", q[i].name, 100 * r->hw[a] / r->hw[b]); }
    VLOG("acct hw %s: %s (%.2f ms a frame, %llu steps read): per frame%s%s%s", label, what, ms, (unsigned long long)r->hwn, line, rn ? "; ratios:" : "", rl);
}
static void st_str(const row_t *r, double nf, char *o, size_t on) {
    if (!r->stn) { snprintf(o, on, "no pipeline statistics"); return; }
    snprintf(o, on, "ran: input vertices %.0f, primitives %.0f, vertex invocations %.0f, clipping in %.0f / out %.0f primitives, fragment invocations %.0f, compute invocations %.0f",
             r->st[0] / nf, r->st[1] / nf, r->st[2] / nf, r->st[3] / nf, r->st[4] / nf, r->st[5] / nf, r->st[6] / nf);
}
static int key_by_ms(const void *a, const void *b) {
    const shkey_t *x = *(shkey_t *const *)a, *y = *(shkey_t *const *)b;
    double dx = x->n_split ? x->over_split : x->ms_c, dy = y->n_split ? y->over_split : y->ms_c; (void)dx; (void)dy;
    double fx = (g_split_frames ? x->over_split / g_split_frames : 0) + (g_frames ? x->ms_c / g_frames : 0), fy = (g_split_frames ? y->over_split / g_split_frames : 0) + (g_frames ? y->ms_c / g_frames : 0);
    return fy > fx ? 1 : fy < fx ? -1 : 0;
}
static int is_mesh(char k, const char *key) { return (k == 'c' && !strncmp(key, "mesh draws", 10)) || (k == 'h' && !strncmp(key, "mesh compute", 12)); }   // the mesh emulation's rows (its dispatches are tagged by shader)
// gprof's summary block (agg_print): its rows sorted by time, the window's frame interval (wall ms) and GPU time a frame
void vka_acct_print(const char *label, double nf, int nrows, const int *row, const char *const *key, const char *kind, const double *ms, double wall_ms, double gpu_ms) {
    if (!vka_acct_on() || !g_row || nf <= 0) return;
    kgsl_window(label, wall_ms);
    // (1) counters: the 10 costliest passes, the mesh emulation's steps, the 4 costliest other dispatches
    int np = 0, nd = 0, nm = 0;
    for (int i = 0; i < nrows; i++) {
        int mesh = is_mesh(kind[i], key[i]);
        if ((kind[i] == 'p' && np < 10) || (mesh && nm++ < 6) || (kind[i] == 'c' && !mesh && nd < 4)) {
            char what[300]; snprintf(what, sizeof what, "%s %s", kind[i] == 'p' ? "pass" : "dispatch", key[i]);
            hw_line(label, what, &g_row[row[i]], nf, ms[i] / nf);
            if (kind[i] == 'p') np++; else if (!mesh) nd++;
        }
    }
    hw_line(label, "the whole frame", &g_tot, nf, gpu_ms);
    if (g_lost || g_hw_fail) VLOG("acct hw %s: %llu queries left open across command buffers, %llu reads failed (of %llu)", label, (unsigned long long)g_lost, (unsigned long long)g_hw_fail, (unsigned long long)(g_hw_read + g_hw_fail));
    // (3) work: asked against ran
    char st[400]; st_str(&g_tot, nf, st, sizeof st);
    const asks_t *a = &g_tot.a;
    VLOG("acct work %s: the game asked a frame: %.0f draws of %.0f vertices (x instances), %.0f mesh draws (%.0f workgroups), %.0f dispatches (%.0f workgroups); the GPU %s",
         label, a->gdraw / nf, a->gvert / nf, a->mdraw / nf, a->mwork / nf, a->cdisp / nf, a->cwg / nf, st);
    VLOG("acct work %s: %.1f pass openings a frame over %.0f target pixels (size x layers summed over openings): %.2f fragment invocations a target pixel; %.1f openings a frame "
         "over the same targets as the pass before (%.2f ms a frame): split passes",
         label, g_openings / nf, g_tot.area / nf, g_tot.area > 0 && g_tot.stn ? (double)g_tot.st[5] / g_tot.area : 0, g_reopen / nf, g_reopen_ms / nf);
    for (int i = 0, n = 0; i < nrows && n < 10; i++) {
        if (kind[i] != 'p') continue; n++;
        unsigned sw = 0, shh = 0, sl = 0; double sa = sscanf(key[i], "%ux%ux%u", &sw, &shh, &sl) == 3 ? (double)sw * shh * (sl ? sl : 1) : 0;   // the target once: overdraw
        const row_t *r = &g_row[row[i]]; char s2[400]; st_str(r, nf, s2, sizeof s2);
        VLOG("acct work %s: pass %s: %.2f ms a frame; asked %.0f draws, %.0f vertices, %.0f mesh draws; %s; %.2f fragments a target pixel; %.2f fragments a target pixel over the frame (overdraw); %.1f of its openings over the pass before's targets",
             label, key[i], ms[i] / nf, r->a.gdraw / nf, r->a.gvert / nf, r->a.mdraw / nf, s2, r->area > 0 && r->stn ? (double)r->st[5] / r->area : 0, sa > 0 && r->stn ? (double)r->st[5] / nf / sa : 0, r->reopen / nf);
    }
    for (int i = 0; i < nrows; i++) if (is_mesh(kind[i], key[i])) {
        const row_t *r = &g_row[row[i]]; char s2[400]; st_str(r, nf, s2, sizeof s2);
        VLOG("acct work %s: %s: %.2f ms a frame; %s", label, key[i], ms[i] / nf, s2);
    }
    // (2) expansion: the 20 costliest shaders
    pthread_mutex_lock(&g_kmu);
    static shkey_t *o[NKEY]; int no = 0; for (int i = 0; i < g_nkey; i++) if (g_key[i].n_split || g_key[i].n_c) o[no++] = &g_key[i];
    qsort(o, (size_t)no, sizeof *o, key_by_ms);
    double est = 0;
    VLOG("acct expansion %s: %d shaders timed (%llu split frames for pixel shaders; DM_VK_GPUPROF_SPLIT=1 makes them), %d keys known; guest = Ampere instructions (16-byte slots, NOPs apart), "
         "SPIR-V = instructions in function bodies, driver = the driver's Instruction Count (FS for pixel shaders)", label, no, (unsigned long long)g_split_frames, g_nkey);
    for (int j = 0; j < no && j < 20; j++) {
        const shkey_t *k = o[j]; int fs = k->n_split > 0; int slot = fs ? 1 : (k->ir3[0] >= 0 ? 0 : 1);
        double t = fs ? (g_split_frames ? k->over_split / g_split_frames : 0) : (g_frames ? k->ms_c / g_frames : 0);
        int drv = k->ir3[slot];
        char cats[700]; size_t cn = 0; cats[0] = 0;
        uint32_t ord[C_N]; for (int c = 0; c < C_N; c++) ord[c] = (uint32_t)c;
        for (int x = 0; x < C_N; x++) for (int y = x + 1; y < C_N; y++) if (k->cat[ord[y]] > k->cat[ord[x]]) { uint32_t tq = ord[x]; ord[x] = ord[y]; ord[y] = tq; }
        for (int c = 0; c < C_N && k->cat[ord[c]] && cn < sizeof cats; c++) cn += (size_t)snprintf(cats + cn, sizeof cats - cn, " %s %u (%.0f%%);", g_cname[ord[c]], k->cat[ord[c]], k->spv ? 100.0 * k->cat[ord[c]] / k->spv : 0);
        VLOG("acct expansion %s: #%d %s %016llx: %.2f ms a frame%s; guest %u (of %u slots, %u NOP/empty, %u EXIT), SPIR-V %u (x%.2f, %u modules), driver %d (x%.2f of guest, x%.2f without its NOPs; NOP %d, MOV %d, COV %d, "
             "(ss) %d, (sy) %d, registers %d, max waves %d, est. cycles %d); SPIR-V by kind:%s",
             label, j + 1, fs ? "pixel" : "compute", (unsigned long long)k->key, t, fs ? " above the split floor" : "", k->guest, k->guest_slots, k->guest_nops, k->guest_exits,
             k->spv, k->guest ? (double)k->spv / k->guest : 0, k->nmod, drv, k->guest && drv > 0 ? (double)drv / k->guest : 0, k->guest && drv > 0 && k->ir3_nop[slot] >= 0 ? (double)(drv - k->ir3_nop[slot]) / k->guest : 0, k->ir3_nop[slot], k->ir3_mov[slot], k->ir3_cov[slot],
             k->ir3_ss[slot], k->ir3_sy[slot], k->ir3_regs[slot], k->ir3_waves[slot], k->ir3_cyc[slot], cats);
        if (k->guest && drv > (int)k->guest) est += t * (1.0 - (double)k->guest / drv);
    }
    pthread_mutex_unlock(&g_kmu);
    frag_print(label);   // (the split frames' fragments by pixel shader)
    img_print(label);
    // (4) the table
    double mesh = 0, disp = 0, host = 0, xfer = 0, bare = 0, pass = 0;
    for (int i = 0; i < nrows; i++) { double m = ms[i] / nf;
        if (kind[i] == 'p') pass += m; else if (is_mesh(kind[i], key[i])) mesh += m; else if (kind[i] == 'c') disp += m;
        else if (kind[i] == 'h') host += m; else if (kind[i] == 'x') xfer += m; else bare += m; }
    double off = wall_ms - gpu_ms; if (off < 0) off = 0;
    VLOG("acct table %s: where a frame's time goes (%.0f frames profiled; console reference: about 16.7 ms a frame at the same raw throughput)", label, nf);
    VLOG("acct table %s:  frame interval (wall)                       %7.2f ms   %.1f fps", label, wall_ms, wall_ms > 0 ? 1000 / wall_ms : 0);
    VLOG("acct table %s:  not on the GPU (CPU / recording / pacing)   %7.2f ms   of which inside the frame's submissions, the GPU waiting for recording %.2f ms (timestamp gaps; profiled frames record without the encoder thread, so this is high)", label, off, g_gap_ms / nf);
    VLOG("acct table %s:  GPU busy                                    %7.2f ms   sum of profiled steps", label, gpu_ms);
    VLOG("acct table %s:   render passes                              %7.2f ms   %.1f openings; %.2f ms in %.1f openings over the pass before's targets (passes we split)", label, pass, g_openings / nf, g_reopen_ms / nf, g_reopen / nf);
    VLOG("acct table %s:   mesh shading emulated through compute      %7.2f ms   the mesh emulation's steps (task, mesh, setup and distribution dispatches; the console runs mesh shaders natively)", label, mesh);
    VLOG("acct table %s:   the game's own dispatches                  %7.2f ms", label, disp);
    VLOG("acct table %s:   clears / copies / uploads                  %7.2f ms   transfer rows", label, xfer);
    VLOG("acct table %s:   upscalers and host passes                  %7.2f ms", label, host);
    VLOG("acct table %s:   steps with nothing recorded (barriers)     %7.2f ms", label, bare);
    VLOG("acct table %s:  estimate: translated code longer than the guest's %6.2f ms   the 20 costliest shaders' time x (1 - guest / driver instructions), where longer", label, est);
    if (g_tot.hwn) {
        int sb = hw_idx("SP_BUSY_CYCLES"), alu = hw_idx("SP_ALU_WORKING_CYCLES"), tps = hw_idx("SP_STALL_CYCLES_TP"), uc = hw_idx("SP_STALL_CYCLES_UCHE"), gb = hw_idx("RBBM_STATUS_MASKED");
        VLOG("acct table %s:  counters (whole frame): SP busy %.3g, ALU working %.3g, texture stall %.3g, memory stall %.3g, GPU busy %.3g cycles a frame", label,
             sb >= 0 ? g_tot.hw[sb] / nf : -1, alu >= 0 ? g_tot.hw[alu] / nf : -1, tps >= 0 ? g_tot.hw[tps] / nf : -1, uc >= 0 ? g_tot.hw[uc] / nf : -1, gb >= 0 ? g_tot.hw[gb] / nf : -1);
    }
}
#else
#include <stdint.h>
void nvn_acct_guest(const uint8_t k8[8], const void *code, uint32_t n) { (void)k8; (void)code; (void)n; }
#endif
