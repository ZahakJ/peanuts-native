// PEANUTS(plus): the driver's own statistics of the shaders it compiles (VK_KHR_pipeline_executable_properties), for measuring the translator's code on the device:
// DM_VK_SH_STATS=<key>[,<key>...] or "all" (restart; unset = off). The device then enables the extension, every pipeline holding a module of such a shader is
// created with VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR and the log gets one line per executable (stage) of it:
//   [vk] shader stats 5684f5e658eda176 (graphics, FS; stages vertex 64c9a81064aa4e85, fragment 5684f5e658eda176): Instruction Count=2124, ...
// (a stage key of 0: a module made from no library shader's words, or one not watched: list its key, or "all")
// with the driver's own names (Turnip: instruction and NOP counts, (ss)/(sy) stalls, full / half registers, waves per core, estimated cycles, private memory ...).
// At most DM_VK_SH_STATS_MAX lines a shader (default 4) and 2,000 in all. A module is tied to the library shader whose words were read last on the same thread
// (vka_shst_key from vka_shader.c lib_words), so a helper module made right after one may be named by it. Turnip reports statistics from its pipeline cache
// too; for a driver that does not, DM_VK_PCACHE=0. Qualcomm's driver has no such extension: one line says so
#if defined(__ANDROID__)
#include "vka.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_on;   // 0 off, 1 listed keys, 2 all
enum { NKEYS = 64, NMODS = 1 << 17 };   // NMODS: slots of the module table (open addressing by handle)
static uint64_t g_keys[NKEYS]; static int g_nkeys, g_max = 4;
static PFN_vkGetPipelineExecutablePropertiesKHR g_props; static PFN_vkGetPipelineExecutableStatisticsKHR g_stats;
static PFN_vkCreateShaderModule g_csm; static PFN_vkDestroyShaderModule g_dsm; static PFN_vkCreateGraphicsPipelines g_cgp; static PFN_vkCreateComputePipelines g_ccp;
static __thread uint64_t t_key;
static void lab_init(void);   // PEANUTS(plus): DM_VK_SH_LAB (below)
static struct { uint64_t m, key; } *g_mods; static int g_nmods;   // m 0 empty, ~0 deleted
static struct { uint64_t key; int n; } g_seen[1024]; static int g_nseen, g_lines;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

int vka_shst_init(void) {
    char *b = calloc(1, 4096); if (!b) return 0;
    if (vka_env_str("DM_VK_SH_STATS", b, 4096) && strcmp(b, "0")) {
        g_on = 1;
        for (char *t = strtok(b, ", "); t; t = strtok(NULL, ", ")) {
            if (!strcmp(t, "all")) g_on = 2;
            else if (strlen(t) == 16 && g_nkeys < NKEYS) g_keys[g_nkeys++] = strtoull(t, NULL, 16);
            else VRED("DM_VK_SH_STATS: %s is not a shader key (16 hex digits) or all", t);
        }
        char m[16]; if (vka_env_str("DM_VK_SH_STATS_MAX", m, sizeof m)) g_max = atoi(m);
    }
    if (!g_on && vka_acct_on()) { g_on = 2; g_max = 1; }   // PEANUTS(plus): DM_VK_ACCT: every shader's statistics, one line each (vka_acct.c takes the counts)
    lab_init();   // PEANUTS(plus): DM_VK_SH_LAB
    free(b);
    return g_on;
}
void vka_shst_key(uint64_t key) { if (g_on) t_key = key; }
static int watched(uint64_t key) {
    if (!key) return 0;
    if (g_on == 2) return 1;
    for (int i = 0; i < g_nkeys; i++) if (g_keys[i] == key) return 1;
    return 0;
}
static size_t slot(uint64_t m) { return (size_t)((m * 0x9E3779B97F4A7C15ull) >> 40) & (NMODS - 1); }
static uint64_t key_of(VkShaderModule mod) {   // under g_mu
    uint64_t m = (uint64_t)(uintptr_t)mod; if (!m || !g_mods) return 0;
    for (size_t i = slot(m), k = 0; k < NMODS && g_mods[i].m; i = (i + 1) & (NMODS - 1), k++) if (g_mods[i].m == m) return g_mods[i].key;
    return 0;
}
// PEANUTS(plus): DM_VK_SH_LAB=<key>[,<key>...] (restart; with DM_VK_SH_STATS or DM_VK_ACCT): each compute pipeline of those shaders is also compiled, never run, from its
// module with one kind of operation taken out, and the log gets the driver's statistics of each ("shader lab <key> <variant>:" lines), to find what the driver's
// instruction count, NOPs and loops come from: noshfl (subgroup shuffles become their own value), noballot (ballots undefined), nosub (both), noload (loads through
// physical pointers undefined: the memory reads' latency), nocall (nothing: the original, as a control)
enum { NLAB = 16 };
static uint64_t g_lab[NLAB]; static int g_nlab;
static struct { uint64_t m, key; uint32_t *w; size_t n; } g_labm[NLAB]; static int g_nlabm;
static void lab_init(void) {
    char *b = calloc(1, 1024); if (!b) return;
    if (vka_env_str("DM_VK_SH_LAB", b, 1024) && strcmp(b, "0"))
        for (char *t = strtok(b, ", "); t && g_nlab < NLAB; t = strtok(NULL, ", ")) if (strlen(t) == 16) g_lab[g_nlab++] = strtoull(t, NULL, 16);
    free(b);
}
static int lab_key(uint64_t k) { for (int i = 0; i < g_nlab; i++) if (g_lab[i] == k) return 1; return 0; }
static void lab_keep(uint64_t m, uint64_t key, const uint32_t *w, size_t n) {   // under g_mu
    if (g_nlabm == NLAB) return;
    uint32_t *c = malloc(n * 4); if (!c) return; memcpy(c, w, n * 4);
    g_labm[g_nlabm].m = m; g_labm[g_nlabm].key = key; g_labm[g_nlabm].w = c; g_labm[g_nlabm].n = n; g_nlabm++;
}
// One variant's words: v 1 noshfl, 2 noballot, 3 nosub, 4 noload
static uint32_t *lab_words(const uint32_t *w, size_t n, int v, size_t *on, uint32_t *changed) {
    uint32_t *o = malloc(n * 4); if (!o) return NULL;
    uint32_t bound = w[3]; uint8_t *phys = calloc(bound ? bound : 1, 1); if (!phys) { free(o); return NULL; }
    size_t k = 0; memcpy(o, w, 20); k = 5; *changed = 0;
    for (size_t i = 5; i < n;) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff; if (!wc || i + wc > n) break;
        int sh = op >= 345 && op <= 348 && wc >= 6, ba = op == 339 && wc >= 5;
        if (op == 32 && wc >= 4 && w[i + 2] == 5349 && w[i + 1] < bound) phys[w[i + 1]] = 1;   // a pointer type to physical storage
        if ((op == 120 || op == 65 || op == 66 || op == 67) && wc >= 4 && w[i + 1] < bound && w[i + 2] < bound && phys[w[i + 1]]) phys[w[i + 2]] = 2;   // a physical pointer value
        if (sh && (v == 1 || v == 3)) { o[k++] = 4u << 16 | 83; o[k++] = w[i + 1]; o[k++] = w[i + 2]; o[k++] = w[i + 4]; (*changed)++; }
        else if (ba && (v == 2 || v == 3)) { o[k++] = 3u << 16 | 1; o[k++] = w[i + 1]; o[k++] = w[i + 2]; (*changed)++; }
        else if (v == 4 && op == 61 && wc >= 4 && w[i + 3] < bound && phys[w[i + 3]] == 2) { o[k++] = 3u << 16 | 1; o[k++] = w[i + 1]; o[k++] = w[i + 2]; (*changed)++; }
        else { memcpy(o + k, w + i, wc * 4); k += wc; }
        i += wc;
    }
    free(phys); *on = k; return o;
}
static void lab_stats(VkDevice d, VkPipeline p, uint64_t key, const char *variant, uint32_t changed) {
    VkPipelineInfoKHR pi = {VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = p};
    VkPipelineExecutableInfoKHR ei = {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = p, .executableIndex = 0};
    uint32_t ns = 0; if (g_stats(d, &ei, &ns, NULL) || !ns) return; (void)pi;
    if (ns > 48) ns = 48;
    VkPipelineExecutableStatisticKHR s[48]; for (uint32_t j = 0; j < ns; j++) s[j] = (VkPipelineExecutableStatisticKHR){VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR};
    if (g_stats(d, &ei, &ns, s) < 0) return;
    char line[1600]; size_t n = 0;
    for (uint32_t j = 0; j < ns && n < sizeof line - 64; j++) {
        if (s[j].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR) continue;
        long long v = s[j].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR ? (long long)s[j].value.i64 : s[j].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR ? (long long)s[j].value.u64 : (long long)s[j].value.f64;
        n += (size_t)snprintf(line + n, sizeof line - n, "%s%s=%lld", n ? ", " : "", s[j].name, v);
    }
    VLOG("shader lab %016llx %s (%u operations changed): %s", (unsigned long long)key, variant, changed, line);
}
static void lab_run(VkDevice d, VkPipelineCache c, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&g_mu);
    uint64_t m = (uint64_t)(uintptr_t)ci->stage.module; int at = -1;
    for (int i = 0; i < g_nlabm; i++) if (g_labm[i].m == m && g_labm[i].w) { at = i; break; }
    uint32_t *w = NULL; size_t n = 0; uint64_t key = 0;
    if (at >= 0) { w = g_labm[at].w; n = g_labm[at].n; key = g_labm[at].key; g_labm[at].w = NULL; }   // (once a module)
    pthread_mutex_unlock(&g_mu);
    if (!w) return;
    static const char *const vn[5] = {"original", "noshfl", "noballot", "nosub", "noload"};
    for (int v = 0; v < 5; v++) {
        size_t on = 0; uint32_t ch = 0; uint32_t *o = lab_words(w, n, v, &on, &ch); if (!o) continue;
        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = on * 4, .pCode = o};
        VkShaderModule mod = VK_NULL_HANDLE; VkPipeline p = VK_NULL_HANDLE;
        if (!g_csm(d, &mi, a, &mod)) {
            VkComputePipelineCreateInfo cp = *ci; cp.stage.module = mod; cp.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR; cp.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
            if (!g_ccp(d, VK_NULL_HANDLE, 1, &cp, a, &p) && p) { lab_stats(d, p, key, vn[v], ch); vk.vkDestroyPipeline(d, p, a); }
            else VLOG("shader lab %016llx %s: the driver refused the variant", (unsigned long long)key, vn[v]);
            g_dsm(d, mod, a);
        }
        free(o);
    }
    free(w); (void)c;
}
static VkResult VKAPI_CALL st_csm(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *m) {
    VkResult r = g_csm(d, ci, a, m);
    if (!r && t_key) {   // every library module (a watched pipeline names all its stages), only watched pipelines report
        if (vka_acct_on()) vka_acct_spv(t_key, ci->pCode, ci->codeSize / 4);   // PEANUTS(plus): DM_VK_ACCT: the module's instructions by kind
        pthread_mutex_lock(&g_mu);
        uint64_t h = (uint64_t)(uintptr_t)*m;
        if (g_mods && h && g_nmods < NMODS / 2) {
            size_t i = slot(h); while (g_mods[i].m && g_mods[i].m != ~0ull && g_mods[i].m != h) i = (i + 1) & (NMODS - 1);
            if (g_mods[i].m != h) g_nmods++;
            g_mods[i].m = h; g_mods[i].key = t_key;
            if (g_nlab && lab_key(t_key)) lab_keep(h, t_key, ci->pCode, ci->codeSize / 4);   // PEANUTS(plus): DM_VK_SH_LAB
        }
        pthread_mutex_unlock(&g_mu);
    }
    return r;
}
static void VKAPI_CALL st_dsm(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&g_mu);
    uint64_t h = (uint64_t)(uintptr_t)m;
    if (g_mods && h) for (size_t i = slot(h), k = 0; k < NMODS && g_mods[i].m; i = (i + 1) & (NMODS - 1), k++) if (g_mods[i].m == h) { g_mods[i].m = ~0ull; g_mods[i].key = 0; break; }   // (a tombstone: the slot stays taken)
    pthread_mutex_unlock(&g_mu);
    g_dsm(d, m, a);
}
static void report(VkDevice d, VkPipeline p, uint64_t key, const char *kind, const char *stages, const uint64_t *skey, const VkShaderStageFlags *sbit, int nst) {
    pthread_mutex_lock(&g_mu);
    int i = 0; while (i < g_nseen && g_seen[i].key != key) i++;
    if (i == g_nseen && g_nseen < 1024) { g_seen[g_nseen].key = key; g_seen[g_nseen++].n = 0; }
    int go = i < g_nseen && g_seen[i].n < g_max && g_lines < 2000; if (go) g_seen[i].n++;
    int acct = vka_acct_on();   // PEANUTS(plus): DM_VK_ACCT: the counts of every pipeline's stages, logged or not
    pthread_mutex_unlock(&g_mu);
    if (!go && !acct) return;
    VkPipelineInfoKHR pi = {VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = p};
    uint32_t ne = 0; if (g_props(d, &pi, &ne, NULL) || !ne) { if (go) VLOG("shader stats %016llx (%s): the driver reports no executable", (unsigned long long)key, kind); return; }
    if (ne > 8) ne = 8;
    VkPipelineExecutablePropertiesKHR ep[8]; for (uint32_t k = 0; k < ne; k++) ep[k] = (VkPipelineExecutablePropertiesKHR){VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR};
    if (g_props(d, &pi, &ne, ep) < 0) return;
    for (uint32_t k = 0; k < ne; k++) {
        VkPipelineExecutableInfoKHR ei = {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = p, .executableIndex = k};
        uint32_t ns = 0; if (g_stats(d, &ei, &ns, NULL) || !ns) continue;
        if (ns > 48) ns = 48;
        VkPipelineExecutableStatisticKHR s[48]; for (uint32_t j = 0; j < ns; j++) s[j] = (VkPipelineExecutableStatisticKHR){VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR};
        if (g_stats(d, &ei, &ns, s) < 0) continue;
        for (int q = 0; acct && q < nst; q++) if (sbit[q] & ep[k].stages) { vka_acct_ir3(skey[q], ep[k].name, s, ns); break; }   // PEANUTS(plus)
        if (!go) continue;
        char line[1600]; size_t n = 0;
        for (uint32_t j = 0; j < ns && n < sizeof line - 64; j++) {
            n += (size_t)snprintf(line + n, sizeof line - n, "%s%s=", j ? ", " : "", s[j].name);
            switch (s[j].format) {
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: n += (size_t)snprintf(line + n, sizeof line - n, "%s", s[j].value.b32 ? "yes" : "no"); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: n += (size_t)snprintf(line + n, sizeof line - n, "%lld", (long long)s[j].value.i64); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: n += (size_t)snprintf(line + n, sizeof line - n, "%llu", (unsigned long long)s[j].value.u64); break;
            default: n += (size_t)snprintf(line + n, sizeof line - n, "%g", s[j].value.f64); break;
            }
        }
        pthread_mutex_lock(&g_mu); g_lines++; pthread_mutex_unlock(&g_mu);
        VLOG("shader stats %016llx (%s, %s%s): %s", (unsigned long long)key, kind, ep[k].name, stages, line);
    }
}
static VkResult VKAPI_CALL st_cgp(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *p) {
    uint64_t key[16] = {0}; int any = 0; char st[16][160];
    uint64_t skey[16][8] = {{0}}; VkShaderStageFlags sbit[16][8] = {{0}}; int nst[16] = {0};   // PEANUTS(plus): each stage's own key (DM_VK_ACCT)
    pthread_mutex_lock(&g_mu);
    for (uint32_t i = 0; i < n && i < 16; i++) {
        size_t sn = 0; st[i][0] = 0;
        for (uint32_t s = 0; s < ci[i].stageCount; s++) {
            uint64_t k = key_of(ci[i].pStages[s].module);
            if (nst[i] < 8) { skey[i][nst[i]] = k; sbit[i][nst[i]++] = ci[i].pStages[s].stage; }
            if (watched(k) && (!key[i] || ci[i].pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT)) { key[i] = k; any = 1; }   // named by the pixel shader when it is one of them
            VkShaderStageFlagBits b = ci[i].pStages[s].stage;   // every stage's own key: "; vertex <key>, fragment <key>"
            const char *nm = b == VK_SHADER_STAGE_VERTEX_BIT ? "vertex" : b == VK_SHADER_STAGE_FRAGMENT_BIT ? "fragment" : b == VK_SHADER_STAGE_GEOMETRY_BIT ? "geometry" :
                             b == VK_SHADER_STAGE_MESH_BIT_EXT ? "mesh" : b == VK_SHADER_STAGE_TASK_BIT_EXT ? "task" : "other";
            if (sn < sizeof st[i] - 40) sn += (size_t)snprintf(st[i] + sn, sizeof st[i] - sn, "%s %s %016llx", sn ? "," : "; stages", nm, (unsigned long long)k);
        }
    }
    pthread_mutex_unlock(&g_mu);
    if (!any || n > 16) return g_cgp(d, c, n, ci, a, p);
    VkGraphicsPipelineCreateInfo cp[16]; memcpy(cp, ci, n * sizeof *ci);
    for (uint32_t i = 0; i < n; i++) if (key[i]) cp[i].flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    VkResult r = g_cgp(d, c, n, cp, a, p);
    if (r >= 0) for (uint32_t i = 0; i < n; i++) if (key[i] && p[i]) report(d, p[i], key[i], (ci[i].flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) ? "graphics library" : "graphics", st[i], skey[i], sbit[i], nst[i]);
    return r;
}
static VkResult VKAPI_CALL st_ccp(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *p) {
    uint64_t key[16] = {0}; int any = 0;
    pthread_mutex_lock(&g_mu);
    for (uint32_t i = 0; i < n && i < 16; i++) { uint64_t k = key_of(ci[i].stage.module); if (watched(k)) { key[i] = k; any = 1; } }
    pthread_mutex_unlock(&g_mu);
    if (!any || n > 16) return g_ccp(d, c, n, ci, a, p);
    VkComputePipelineCreateInfo cp[16]; memcpy(cp, ci, n * sizeof *ci);
    for (uint32_t i = 0; i < n; i++) if (key[i]) cp[i].flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    VkResult r = g_ccp(d, c, n, cp, a, p);
    if (r >= 0) for (uint32_t i = 0; i < n; i++) if (key[i] && p[i]) report(d, p[i], key[i], "compute", "", &key[i], (const VkShaderStageFlags[]){VK_SHADER_STAGE_COMPUTE_BIT}, 1);
    if (r >= 0 && g_nlab) for (uint32_t i = 0; i < n; i++) if (key[i] && p[i] && lab_key(key[i])) lab_run(d, c, &ci[i], a);   // PEANUTS(plus): DM_VK_SH_LAB
    return r;
}
// After the device is made with the extension (ext 1) or without it: the wrappers go over the FPCR wrappers, under the pool feedback's module hook (its rewritten
// modules pass through st_csm)
void vka_shst_hook(VkDevice d, int ext) {
    if (!g_on) return;
    if (!ext) { VLOG("shader stats (DM_VK_SH_STATS): this driver has no VK_KHR_pipeline_executable_properties"); g_on = 0; return; }
    g_props = (PFN_vkGetPipelineExecutablePropertiesKHR)vk.vkGetDeviceProcAddr(d, "vkGetPipelineExecutablePropertiesKHR");
    g_stats = (PFN_vkGetPipelineExecutableStatisticsKHR)vk.vkGetDeviceProcAddr(d, "vkGetPipelineExecutableStatisticsKHR");
    g_mods = calloc(NMODS, sizeof *g_mods);
    if (!g_mods || !g_props || !g_stats || !vk.vkCreateShaderModule || !vk.vkDestroyShaderModule || !vk.vkCreateGraphicsPipelines || !vk.vkCreateComputePipelines) { g_on = 0; return; }
    g_csm = vk.vkCreateShaderModule; vk.vkCreateShaderModule = st_csm; g_dsm = vk.vkDestroyShaderModule; vk.vkDestroyShaderModule = st_dsm;
    g_cgp = vk.vkCreateGraphicsPipelines; vk.vkCreateGraphicsPipelines = st_cgp; g_ccp = vk.vkCreateComputePipelines; vk.vkCreateComputePipelines = st_ccp;
    VLOG("shader stats (DM_VK_SH_STATS): the driver's statistics of %s, at most %d lines a shader", g_on == 2 ? "every shader" : "the shaders listed", g_max);
}
#endif
