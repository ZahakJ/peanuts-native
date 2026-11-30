// SPDX-FileCopyrightText: Copyright 2026 Hokkaido contributors (the compute mesh emulation: pavelgajdo/Hokkaido #569 per-submission arena, #642 descriptor budget)
// SPDX-FileCopyrightText: Copyright 2026 Banana Native (this port)
// SPDX-License-Identifier: GPL-3.0-or-later
//
// NVN2 task and mesh draws through compute (docs/reference/rendering.md "Mesh draws through compute"), the Vulkan side that is not a draw: each task / mesh shader's
// compute form and vertex shader (made from the library's own modules by vka_memu_spv.c, as derived shaders with keys of their own, so the pipeline cache and the
// prewarm list keep them), the arena the converted modules write into (device-local, one per submission in flight, grown when a submission asked for more), and the
// helper passes (memu/memu_setup.comp, memu/memu_dist.comp). The batches of a pass's draws are vka_draw.c's (vka_memu_draw.inc); the look-ahead that finds them is
// vka_exec.c's memu_scan. GPL-3.0-or-later: see vka_memu_abi.h.
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_memu.h"
#include "vka_memu_abi.h"
#include "vka_memu_helpers_spv.h"
#include "vka_spvpatch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t vka_memu_n_batches, vka_memu_n_draws, vka_memu_n_splits, vka_memu_n_skip;
extern uint64_t vka_memu_n_cross, vka_memu_n_dropped, vka_memu_n_nbar;   // vka_memu_draw.inc
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *stage_name(int st) { return st == DMSH_VK_STAGE_TS ? "task" : "mesh"; }

// ---------- Shaders ----------
static VkShaderModule make_module(const uint32_t *w, size_t n) {
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n * 4, .pCode = w};
    VkShaderModule m = VK_NULL_HANDLE; if (vk.vkCreateShaderModule(V.dev, &ci, NULL, &m)) m = VK_NULL_HANDLE;
    return m;
}
vka_memu_sh *vka_memu_of(vka_shader *s) {
    if (!s || !s->e || (s->e->stage != DMSH_VK_STAGE_TS && s->e->stage != DMSH_VK_STAGE_MS)) return NULL;
    pthread_mutex_lock(&g_mu);
    vka_memu_sh *d = s->memu_d;
    if (d) { pthread_mutex_unlock(&g_mu); return d->state > 0 ? d : NULL; }
    d = calloc(1, sizeof *d); char err[256] = ""; size_t nb = 0;
    extern __thread int vka_gmem_skip; vka_gmem_skip = 1;   // PEANUTS(plus): the layout from the library's own words (cs_of)
    uint32_t *w = vka_shader_memu_words(s, &nb, err, sizeof err); vka_gmem_skip = 0;
    if (w && vka_memu_layout_of(w, nb / 4, &d->L, err, sizeof err)) {
        d->state = 1;
        // The storage buffers its stage binds and the emulation's two, within the device's limit for one compute stage (Hokkaido #642). And its workgroup
        for (unsigned i = 0; i < s->e->bind_count; i++) if (s->b[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) d->nsb += s->b[i].count ? s->b[i].count : 1;
        d->nsb += 2;
        if (d->nsb > V.props.limits.maxPerStageDescriptorStorageBuffers) { snprintf(err, sizeof err, "%u storage buffers with the arena and the records, the device's compute stage takes %u", d->nsb, V.props.limits.maxPerStageDescriptorStorageBuffers); d->state = -1; }
        if (d->L.threads > V.props.limits.maxComputeWorkGroupInvocations) { snprintf(err, sizeof err, "a workgroup of %u invocations", d->L.threads); d->state = -1; }
        d->ce = *s->e; d->ce.stage = DMSH_VK_STAGE_CS; d->ce.key = s->key ^ VKA_MEMU_KEY_CS;
        memset(&d->ve, 0, sizeof d->ve); d->ve.key = s->key ^ VKA_MEMU_KEY_VS; d->ve.stage = DMSH_VK_STAGE_VS;
    } else d->state = -1;
    free(w);
    if (d->state < 0) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VRED("%s shader %016llx is not drawn through compute: %s; its draws are skipped", stage_name(s->e->stage), (unsigned long long)s->key, err); }
    else { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOG("%s shader %016llx through compute: %u x %u x %u invocations%s", stage_name(s->e->stage), (unsigned long long)s->key, d->L.local[0], d->L.local[1], d->L.local[2],
                                                                     d->L.task ? "" : d->L.indexed ? ", indexed triangles" : d->L.points ? ", points" : ", triangles with per-primitive values"); }
    s->memu_d = d;
    pthread_mutex_unlock(&g_mu);
    return d->state > 0 ? d : NULL;
}
// A derived shader: s's fields, its own entry, key and module (vka_shader_remap's form)
static vka_shader *derive(vka_shader *s, const dmsh_vk_entry *e, VkShaderModule mod, uint8_t kind) {
    vka_shader *v = calloc(1, sizeof *v);
    *v = *s; memset(v->mods, 0, sizeof v->mods); v->mods[DMSH_VK_MOD_BASE] = mod;
    v->vin = v->fout = NULL; v->img = NULL; v->tex = NULL; v->gslink = NULL; v->gs_claim = VK_NULL_HANDLE; v->inst_bind = 0; v->frz[0] = v->frz[1] = VK_NULL_HANDLE; v->frz_none = 1;
    v->memu_d = NULL; v->memu = kind; v->e = e; v->key = e->key; v->chash = 0;
    if (kind == 2) { v->b = NULL; v->c1_len = 0; }
    return v;
}
// PEANUTS(plus): DM_VK_MEMU_DUMP=<key>[,<key>...] (restart): a task or mesh shader's library module and its compute form, as SPIR-V words, written to
// $DM_TEMP/memu-<key>-<src|cs>[-gl].spv when the form is made, for reading off the phone (spirv-dis); logged once each
static void memu_dump(uint64_t key, int gl, const uint32_t *src, size_t nsrc, const uint32_t *cs, size_t ncs) {
    char want[1024], hex[17]; const char *dir = getenv("DM_TEMP");
    if (!dir || !vka_env_str("DM_VK_MEMU_DUMP", want, sizeof want)) return;
    snprintf(hex, sizeof hex, "%016llx", (unsigned long long)key); if (!strstr(want, hex)) return;
    for (int k = 0; k < 2; k++) { const uint32_t *w = k ? cs : src; size_t n = k ? ncs : nsrc; if (!w || !n) continue;
        char p[512]; snprintf(p, sizeof p, "%s/memu-%s-%s%s%s.spv", dir, hex, k ? "cs" : "src", gl & 1 ? "-gl" : "", gl & 2 ? "-gm" : "");
        FILE *f = fopen(p, "wb"); if (!f) { VRED("DM_VK_MEMU_DUMP: cannot write %s", p); continue; }
        fwrite(w, 4, n, f); fclose(f); VLOG("DM_VK_MEMU_DUMP: %s (%zu words)", p, n); }
}
// PEANUTS(plus): two compute forms of a shader whose raw loads DM_VK_GMEM_FAST=2 rewrites (vka_shader.c gmem_words, vka_spvgmem.c): gm 1 from the rewritten words
// (its key XOR VKA_MEMU_KEY_GM), gm 0 from the library's own. DM_VK_MESH_GMEM (live; default 1) picks the one a batch dispatches, so an A/B phase can compare them;
// a shader the rewrite leaves as it is has one form
// PEANUTS(plus): pk 1, a task shader's form with two of its 32-invocation workgroups in each compute workgroup (vka_memu_spv.c vka_memu_cs2's pack; key XOR
// VKA_MEMU_KEY_PK): DM_VK_MESH_PACK_TASK / DM_VK_MESH_PACK_MESH (below). One the pack refuses is logged once and has the unpacked form
// PEANUTS(plus): sg 1, the form whose subgroup ballots and shuffles go through workgroup memory (vka_memu_spv.c vka_memu_sg_lds; key XOR VKA_MEMU_KEY_SG):
// DM_VK_MESH_SG_LDS (live; vk_opt mesh_sg_lds). A form with none of them has the one form
static vka_shader *cs_of(vka_shader *s, int gl, int gm, int pk, int sg);
// DM_VK_MESH_PACK_TASK (live; vk_opt mesh_pack) for task shaders, DM_VK_MESH_PACK_MESH (live; vk_opt mesh_pack_mesh) for mesh shaders: Ocarina of Time's task shader
// 99280b7b8aae78df packed ran -14 %, its mesh shaders eb021183bf9b0092 +34 % and 65a079a285d693a0 +11 % (plus45 on the AYN Thor, Turnip T30), so mesh shaders stay unpacked
vka_shader *vka_memu_cs_of(vka_shader *s, int gl) {
    int task = s && s->e && s->e->stage == DMSH_VK_STAGE_TS;
    int pk = task ? VKA_ENV("DM_VK_MESH_PACK_TASK", vka_opt(VKA_OPT_MESH_PACK)) : VKA_ENV("DM_VK_MESH_PACK_MESH", vka_opt(VKA_OPT_MESH_PACK_MESH));
    int sg = VKA_ENV("DM_VK_MESH_SG_LDS", vka_opt(VKA_OPT_MESH_SG_LDS));   // PEANUTS(plus): 1 ballots and shuffles, 2 shuffles only, 3 ballots only
    return cs_of(s, gl, VKA_ENV("DM_VK_MESH_GMEM", 1) != 0, pk != 0, sg >= 1 && sg <= 3 ? sg : 0);
}
static vka_shader *cs_of(vka_shader *s, int gl, int gm, int pk, int sg) {
    vka_memu_sh *d = vka_memu_of(s); if (!d) return NULL;
    gl = gl && (s->e->flags & DMSH_VK_F_GL_DEPTH) ? 1 : 0; gm = gm ? 1 : 0; pk = pk ? 1 : 0; sg = sg >= 1 && sg <= 3 ? sg : 0;
    pthread_mutex_lock(&g_mu); vka_shader *have = d->cs[gl][gm][pk][sg]; int same = d->gm_same, pkbad = d->pk_bad, sgnone = d->sg_none; pthread_mutex_unlock(&g_mu);
    if (have) return have;
    if (sg && (sgnone >> sg & 1)) return cs_of(s, gl, gm, pk, 0);
    if (pk && pkbad) return cs_of(s, gl, gm, 0, sg);
    if (gm && same > 0) return cs_of(s, gl, 0, pk, sg);
    char err[256] = ""; size_t nb = 0, fn = 0, on = 0;
    extern __thread int vka_gmem_skip;
    vka_gmem_skip = !gm; uint32_t *w = vka_shader_memu_words(s, &nb, err, sizeof err); vka_gmem_skip = 0;
    if (gm && w && !same) {   // the rewrite left it as it is: the one form
        size_t n0 = 0; char e0[64]; vka_gmem_skip = 1; uint32_t *w0 = vka_shader_memu_words(s, &n0, e0, sizeof e0); vka_gmem_skip = 0;
        int eq = w0 && n0 == nb && !memcmp(w0, w, nb); free(w0);
        pthread_mutex_lock(&g_mu); d->gm_same = eq ? 1 : -1; pthread_mutex_unlock(&g_mu);
        if (eq) { free(w); return cs_of(s, gl, 0, pk, sg); }
    }
    uint32_t *fz = w ? vka_spv_spec_freeze(w, nb / 4, DMSH_VK_SPEC_GL_DEPTH, (uint32_t)gl, &fn) : NULL;   // (folded: Qualcomm's lanes read 0 in a compute module with a specialization constant)
    uint32_t *o = w ? vka_memu_cs2(fz ? fz : w, fz ? fn : nb / 4, pk, V.props.limits.maxComputeSharedMemorySize, &on, err, sizeof err) : NULL;
    if (pk && !o && w) {   // refused (err says why): the unpacked form from now on
        VLOG("%s shader %016llx: two workgroups a compute workgroup refused (%s): one each (DM_VK_MESH_PACK_TASK / _MESH)", stage_name(s->e->stage), (unsigned long long)s->key, err);
        free(w); free(fz); pthread_mutex_lock(&g_mu); d->pk_bad = 1; pthread_mutex_unlock(&g_mu); return cs_of(s, gl, gm, 0, sg);
    }
    if (pk && o) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOG("%s shader %016llx: two of its workgroups a compute workgroup of 64 (DM_VK_MESH_PACK_TASK / _MESH)", stage_name(s->e->stage), (unsigned long long)s->key); }
    if (sg && o) {   // PEANUTS(plus): DM_VK_MESH_SG_LDS (above)
        size_t sn = 0; uint32_t nr = 0; char se[128]; uint32_t *so = vka_memu_sg_lds(o, on, &sn, &nr, se, sizeof se, sg == 1 ? 3 : sg == 2 ? 1 : 2);
        if (!so) { if (se[0]) VRED("%s shader %016llx: subgroup operations not moved to workgroup memory (%s)", stage_name(s->e->stage), (unsigned long long)s->key, se);
                   free(w); free(fz); free(o); pthread_mutex_lock(&g_mu); d->sg_none |= 1 << sg; pthread_mutex_unlock(&g_mu); return cs_of(s, gl, gm, pk, 0); }
        { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOG("%s shader %016llx: %u subgroup ballots and shuffles through workgroup memory (DM_VK_MESH_SG_LDS)", stage_name(s->e->stage), (unsigned long long)s->key, nr); }
        free(o); o = so; on = sn;
    }
    memu_dump(s->key, gl | gm << 1 | pk << 2, w, nb / 4, o, on);   // PEANUTS(plus): DM_VK_MEMU_DUMP (above)
    VkShaderModule mod = o ? make_module(o, on) : VK_NULL_HANDLE;
    free(w); free(fz); free(o);
    if (!mod) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VRED("%s shader %016llx: its compute form%s not made (%s); its draws are skipped", stage_name(s->e->stage), (unsigned long long)s->key,
                                                                         gm ? " with raw loads by base pointer" : "", err[0] ? err : "vkCreateShaderModule failed"); return NULL; }
    dmsh_vk_entry *e = malloc(sizeof *e); *e = d->ce; e->key = s->key ^ VKA_MEMU_KEY_CS ^ (gl ? VKA_MEMU_KEY_GL : 0) ^ (gm ? VKA_MEMU_KEY_GM : 0) ^ (pk ? VKA_MEMU_KEY_PK : 0) ^ (sg ? VKA_MEMU_KEY_SG : 0) ^ (sg > 1 ? (uint64_t)sg * VKA_MEMU_KEY_SGW : 0);
    if (sg) e->shared += 66 * 4;   // (the same words whichever ops moved)   // PEANUTS(plus): the ballot and shuffle words
    e->flags &= (uint16_t)~DMSH_VK_F_GL_DEPTH;   // (the depth convention is in the module)
    vka_shader *v = derive(s, e, mod, 1);
    pthread_mutex_lock(&g_mu);
    if (d->cs[gl][gm][pk][sg]) { vka_shader *h = d->cs[gl][gm][pk][sg]; pthread_mutex_unlock(&g_mu); vk.vkDestroyShaderModule(V.dev, mod, NULL); free(v); free(e); return h; }
    d->cs[gl][gm][pk][sg] = v; pthread_mutex_unlock(&g_mu);
    return v;
}
vka_shader *vka_memu_vs_of(vka_shader *s) {
    vka_memu_sh *d = vka_memu_of(s); if (!d || d->L.task) return NULL;
    pthread_mutex_lock(&g_mu); vka_shader *have = d->vs; pthread_mutex_unlock(&g_mu);
    if (have) return have;
    char err[256] = ""; size_t on = 0;
    uint32_t *o = vka_memu_vs(&d->L, &on, err, sizeof err);
    VkShaderModule mod = o ? make_module(o, on) : VK_NULL_HANDLE; free(o);
    if (!mod) { VRED_ONCE("mesh shader %016llx: the vertex shader of its output not made (%s); its draws are skipped", (unsigned long long)s->key, err[0] ? err : "vkCreateShaderModule failed"); return NULL; }
    vka_shader *v = derive(s, &d->ve, mod, 2);
    memset(v->fcomp, 0xf, sizeof v->fcomp);
    pthread_mutex_lock(&g_mu);
    if (d->vs) { vka_shader *h = d->vs; pthread_mutex_unlock(&g_mu); vk.vkDestroyShaderModule(V.dev, mod, NULL); free(v); return h; }
    d->vs = v; pthread_mutex_unlock(&g_mu);
    return v;
}
vka_shader *vka_memu_by_key(uint64_t key) {
    for (int i = 0; i < 33; i++) {   // i 32: the vertex shader; else a compute form, bit 0 GL depth, bit 1 the rewritten raw loads, bit 2 the pack, bits 3-4 subgroup operations in workgroup memory (PEANUTS(plus): bits 1-4)
        int sg = i >> 3 & 3;
        uint64_t t = i == 32 ? VKA_MEMU_KEY_VS : VKA_MEMU_KEY_CS ^ (i & 1 ? VKA_MEMU_KEY_GL : 0) ^ (i & 2 ? VKA_MEMU_KEY_GM : 0) ^ (i & 4 ? VKA_MEMU_KEY_PK : 0) ^ (sg ? VKA_MEMU_KEY_SG : 0) ^ (sg > 1 ? (uint64_t)sg * VKA_MEMU_KEY_SGW : 0);
        uint64_t k = key ^ t;
        if (!vka_shader_lib_has(k)) continue;
        vka_shader *s = vka_shader_by_key(k); if (!s || !s->e || s->e->stage < DMSH_VK_STAGE_TS) continue;
        return i == 32 ? vka_memu_vs_of(s) : cs_of(s, i & 1, i >> 1 & 1, i >> 2 & 1, sg);
    }
    return NULL;
}

int vka_memu_vs_feeds(vka_shader *vs, vka_shader *fs) {
    if (!vs || vs->memu != 2 || !fs || !fs->e || fs->e->stage != DMSH_VK_STAGE_FS) return 1;
    vka_shader *ms = vka_shader_by_key(vs->key ^ VKA_MEMU_KEY_VS); vka_memu_sh *d = ms ? vka_memu_of(ms) : NULL;
    if (!d) return 1;
    char err[128]; size_t nb = 0; uint64_t in = 0;
    uint32_t *w = vka_shader_memu_words(fs, &nb, err, sizeof err);   // (the pixel shader's base words; their inputs are every module's)
    int known = w && vka_memu_fs_input_locs(w, nb / 4, &in);
    free(w);
    if (known && vka_acct_on()) {   // PEANUTS(plus): DM_VK_ACCT: how much of the arena's vertex words this pairing reads (the room to write only those)
        static _Atomic int n; int rd = 0; for (int i = 0; i < d->L.nvloc; i++) if (in >> d->L.vloc[i] & 1) rd++;
        if (atomic_fetch_add(&n, 1) < 64) VLOG("acct arena: mesh shader %016llx with pixel shader %016llx: %d of its %d per-vertex locations read: %u of %u words a vertex needed (%s)", (unsigned long long)ms->key,
                                              (unsigned long long)fs->key, rd, d->L.nvloc, 4 + (d->L.point_size ? 1 : 0) + 4 * (uint32_t)rd, d->L.vw, d->L.indexed ? "indexed" : "expanded");
    }
    return !known || !(in & ~vka_memu_vs_locs(&d->L));
}

// ---------- The arena ----------
// One per submission in flight: taken at the submission's first emulated batch (its counter cleared in the command buffer), given the submission's fence at its commit
// (vka_memu_retire), free again once that fence is done. Its control words are host-visible: before reuse, the most the last submission asked for is read, and an arena
// that was too small is made again larger (to DM_VK_MESH_EMU_MB, default 256 MiB; it starts at 16 MiB)
enum { NARENA = 6 };
typedef struct { VkBuffer buf, ctl; VkDeviceMemory mem, cmem; volatile uint32_t *cp; uint32_t words; uint64_t fence; int used; } arena;
static arena g_ar[NARENA]; static int g_cur = -1;
static void arena_free(arena *a) {
    if (a->buf) { vk.vkDestroyBuffer(V.dev, a->buf, NULL); vk.vkFreeMemory(V.dev, a->mem, NULL); }
    a->buf = VK_NULL_HANDLE; a->mem = VK_NULL_HANDLE; a->words = 0;
}
static int arena_make(arena *a, uint32_t words) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)words * 4, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &a->buf)) { a->buf = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, a->buf, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); if (t == UINT32_MAX) t = vka_mem_type(mr.memoryTypeBits, 0, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &a->mem) || vk.vkBindBufferMemory(V.dev, a->buf, a->mem, 0)) {
        if (a->mem) vk.vkFreeMemory(V.dev, a->mem, NULL); vk.vkDestroyBuffer(V.dev, a->buf, NULL); a->buf = VK_NULL_HANDLE; a->mem = VK_NULL_HANDLE; return 0; }
    a->words = words; vka_mem_grew(mr.size);
    if (!a->ctl) {
        VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 64, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        if (vk.vkCreateBuffer(V.dev, &ci, NULL, &a->ctl)) { a->ctl = VK_NULL_HANDLE; arena_free(a); return 0; }
        vk.vkGetBufferMemoryRequirements(V.dev, a->ctl, &mr);
        t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
        VkMemoryAllocateInfo ci2 = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t}; void *p = NULL;
        if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ci2, NULL, &a->cmem) || vk.vkBindBufferMemory(V.dev, a->ctl, a->cmem, 0) || vk.vkMapMemory(V.dev, a->cmem, 0, VK_WHOLE_SIZE, 0, &p)) {
            if (a->cmem) vk.vkFreeMemory(V.dev, a->cmem, NULL); vk.vkDestroyBuffer(V.dev, a->ctl, NULL); a->ctl = VK_NULL_HANDLE; a->cmem = VK_NULL_HANDLE; arena_free(a); return 0; }
        a->cp = p; a->cp[VKA_MEMU_CTL_COUNTER] = a->cp[VKA_MEMU_CTL_ASKED] = 0;
    }
    return 1;
}
int vka_memu_arena(VkCommandBuffer cb, VkBuffer *buf, VkBuffer *ctl, uint32_t *cap) {
    if (g_cur < 0) {
        uint64_t done = vka_done(); int k = -1;
        for (int i = 0; i < NARENA && k < 0; i++) if (g_ar[i].buf && !g_ar[i].used && g_ar[i].fence <= done) k = i;
        for (int i = 0; i < NARENA && k < 0; i++) if (!g_ar[i].buf) k = i;
        if (k < 0) { VRED_ONCE("mesh draws through compute: more than %d submissions in flight with them; the draws of this one are skipped", NARENA); return 0; }
        arena *a = &g_ar[k];
        uint32_t maxw = (uint32_t)((uint64_t)VKA_ENV("DM_VK_MESH_EMU_MB", 256) << 18), want = 4u << 20;   // (words: 16 MiB to start)
        uint32_t rng = V.props.limits.maxStorageBufferRange / 4; if (rng && maxw > rng) maxw = rng;   // (bound whole as a storage buffer)
        if (maxw < want) want = maxw;
        if (a->buf && a->cp && a->cp[VKA_MEMU_CTL_ASKED] > a->words && a->words < maxw) {   // the last submission asked for more: larger, up to the limit
            uint64_t asked = a->cp[VKA_MEMU_CTL_ASKED], w = a->words; while (w < asked && w < maxw) w *= 2; if (w > maxw) w = maxw;
            VLOG("mesh draws through compute: a submission asked for %.1f MiB of arena, it had %.1f: now %.1f MiB (DM_VK_MESH_EMU_MB=%u at most)", asked / 262144.0, a->words / 262144.0, w / 262144.0, maxw >> 18);
            arena_free(a); want = (uint32_t)w;
        } else if (a->buf && a->cp && a->cp[VKA_MEMU_CTL_ASKED] > a->words) VRED_ONCE("mesh draws through compute: a submission asked for %.1f MiB of arena, more than DM_VK_MESH_EMU_MB=%u: some mesh workgroups were not drawn",
                                                                                    a->cp[VKA_MEMU_CTL_ASKED] / 262144.0, maxw >> 18);
        else if (a->buf) want = a->words;
        if (!a->buf && !arena_make(a, want)) { VRED_ONCE("mesh draws through compute: no arena of %.0f MiB; the mesh draws are skipped", want / 262144.0); return 0; }
        a->used = 1; g_cur = k;
        vk.vkCmdFillBuffer(cb, a->ctl, 0, 64, 0);   // (outside a pass; the batch's barrier after it)
    }
    arena *a = &g_ar[g_cur]; *buf = a->buf; *ctl = a->ctl; *cap = a->words;
    return 1;
}
void vka_memu_retire(uint64_t fence) { if (g_cur >= 0) { g_ar[g_cur].fence = fence; g_ar[g_cur].used = 0; g_cur = -1; } }

// ---------- The helper passes ----------
int vka_memu_helpers(VkPipeline *setup, VkPipeline *dist, VkPipelineLayout *layout) {
    static int state; static VkPipeline ps, pd; static VkPipelineLayout pl;
    if (!state) {
        state = -1;
        VkDescriptorSetLayoutBinding b[3]; for (uint32_t i = 0; i < 3; i++) b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 3, .pBindings = b};
        VkDescriptorSetLayout sl; VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        if (!V.push_desc || vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &sl)) { VRED("mesh draws through compute: no push descriptors for the helper passes; the mesh draws are skipped"); return 0; }
        VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
        if (vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &pl)) return 0;
        const uint32_t *code[2] = {SPV_MEMU_SETUP, SPV_MEMU_DIST}; size_t len[2] = {sizeof SPV_MEMU_SETUP, sizeof SPV_MEMU_DIST}; VkPipeline *out[2] = {&ps, &pd};
        for (int i = 0; i < 2; i++) {
            VkShaderModule m = make_module(code[i], len[i] / 4); if (!m) return 0;
            VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"}};
            VkResult r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, out[i]); vk.vkDestroyShaderModule(V.dev, m, NULL);
            if (r) { VRED("mesh draws through compute: helper pipeline %d: %d", i, r); return 0; }
        }
        state = 1;
    }
    if (state < 0) return 0;
    *setup = ps; *dist = pd; *layout = pl; return 1;
}
void vka_memu_stats(char *b, size_t n) {
    static uint64_t b0, d0, s0, k0, c0, x0, r0;
    extern uint64_t vka_memu_n_rc, vka_memu_n_rcstop; static uint64_t rc0, rs0; uint64_t nrc = vka_memu_n_rc - rc0, nrs = vka_memu_n_rcstop - rs0; rc0 = vka_memu_n_rc; rs0 = vka_memu_n_rcstop;   // PEANUTS
    extern uint64_t vka_memu_n_rtx, vka_memu_n_rtxstop; static uint64_t rx0, rxs0; uint64_t nrx = vka_memu_n_rtx - rx0, nrxs = vka_memu_n_rtxstop - rxs0; rx0 = vka_memu_n_rtx; rxs0 = vka_memu_n_rtxstop;   // PEANUTS
    uint64_t nb = vka_memu_n_batches - b0, nd = vka_memu_n_draws - d0, ns = vka_memu_n_splits - s0, nk = vka_memu_n_skip - k0, nc = vka_memu_n_cross - c0, nx = vka_memu_n_dropped - x0;
    uint64_t nr = vka_memu_n_nbar - r0;
    b0 = vka_memu_n_batches; d0 = vka_memu_n_draws; s0 = vka_memu_n_splits; k0 = vka_memu_n_skip; c0 = vka_memu_n_cross; x0 = vka_memu_n_dropped; r0 = vka_memu_n_nbar;
    if (!nb && !nd) { if (n) b[0] = 0; return; }
    snprintf(b, n, "mesh draws through compute: %llu draws in %llu batches (%.1f a batch), %llu render passes split for one, %llu not prepared; %llu draws prepared past a game barrier "
             "(DM_VK_MESH_EMU_BAR), %llu of them dropped at a barrier that ended the pass; %llu compute barriers besides one full barrier a batch; %llu draws prepared past a render condition (DM_VK_MESH_EMU_RC), %llu look-aheads stopped there by a shader that writes memory; %llu draws prepared past another pass's SET_RT (DM_VK_MESH_EMU_RTX), %llu look-aheads stopped there by a shader that is not hoistable", (unsigned long long)nd, (unsigned long long)nb,
             nb ? (double)nd / (double)nb : 0.0, (unsigned long long)ns, (unsigned long long)nk, (unsigned long long)nc, (unsigned long long)nx, (unsigned long long)nr, (unsigned long long)nrc, (unsigned long long)nrs, (unsigned long long)nrx, (unsigned long long)nrxs);
}
#endif
