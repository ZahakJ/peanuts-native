// PEANUTS(plus): loads through physical pointers (DM_VK_PSB_TUNE; vka_shader.c gmem_words after the guest + delta rewrite, the shader lab's gdvec / gdro
// variants). The guest + delta rewrite (vka_spvgmem.c vka_spv_gdelta) reads a 16-byte guest load as four 32-bit loads at base + 0, 4, 8 and 12, each through a
// pointer of its own; on Turnip Ocarina of Time's model vertex shader b1f06157308e3b22 (70 such loads) keeps 48 registers, 4 waves and 340 spill stores.
// VKA_PSB_VEC: a run of such loads in one block (base, base + 4, ... at most 16 bytes, nothing between them that stores, calls or waits) becomes one vector load
// with the same alignment and its components. VKA_PSB_RO: every pointer made from an integer and used only by loads points into a Block struct whose one
// member is NonWritable, so the driver may treat the memory as read-only (move, merge or hoist the loads). Neither changes what a load reads
#include "vka_spvpsb.h"
#include <stdlib.h>
#include <string.h>

enum { OpTypeInt = 21, OpTypeVector = 23, OpTypeStruct = 30, OpTypePointer = 32, OpConstant = 43, OpFunction = 54, OpFunctionCall = 57, OpLoad = 61, OpStore = 62,
       OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72, OpCompositeExtract = 81, OpConvertUToPtr = 120, OpIAdd = 128, OpLabel = 248,
       SCPSB = 5349, DecBlock = 2, DecNonWritable = 24, DecOffset = 35 };

typedef struct { uint32_t *w; size_t n, cap; int oom; } ob;
static void put(ob *o, uint32_t x) {
    if (o->oom) return;
    if (o->n == o->cap) { size_t c = o->cap ? 2 * o->cap : 4096; uint32_t *p = realloc(o->w, c * 4); if (!p) { o->oom = 1; return; } o->w = p; o->cap = c; }
    o->w[o->n++] = x;
}
static void putn(ob *o, const uint32_t *x, size_t n) { for (size_t i = 0; i < n; i++) put(o, x[i]); }
#define E(o, op, ...) do { const uint32_t a_[] = {__VA_ARGS__}; put((o), (uint32_t)(sizeof a_ / 4 + 1) << 16 | (op)); for (size_t k_ = 0; k_ < sizeof a_ / 4; k_++) put((o), a_[k_]); } while (0)

static int stops_run(uint32_t op) {   // what ends a run of loads: a block's end, a store, a call, an atomic or a barrier
    return op == OpLabel || (op >= 249 && op <= 255) || op == OpStore || op == OpFunctionCall || (op >= 224 && op <= 242) || op == 63 /*OpCopyMemory*/;
}

typedef struct { uint32_t p0, v0, base, n, vt, pt, pv, vv, ld; } grp_t;   // a run: head pointer and load, base, words, vector type and its pointer type, new ids, head load index
typedef struct { uint32_t t, pt, s, ps; } ro_t;                            // a pointee, its pointer type, the Block struct and the pointer to it

uint32_t *vka_spv_psb_tune(const uint32_t *w, size_t nw, int flags, size_t *out_nw, uint32_t *nvec, uint32_t *nro) {
    *nvec = 0; *nro = 0; *out_nw = 0;
    if (nw < 5 || w[0] != 0x07230203 || !(flags & (VKA_PSB_VEC | VKA_PSB_RO))) return NULL;
    uint32_t bound = w[3], nx = bound;
    uint32_t *def = calloc(bound, 4), *psb = calloc(bound, 4), *ext = calloc(bound, 4); uint64_t *cv = calloc(bound, 8);
    uint8_t *bad = calloc(bound, 1), *uses = calloc(bound, 1), *c64 = calloc(bound, 1), *skip = calloc(bound, 1), *exk = calloc(bound, 1); uint32_t *head = calloc(bound, 4);
    grp_t *g = NULL; uint32_t ng = 0; ro_t ro[16]; int nro_t = 0; uint32_t *res = NULL; ob o = {0};
    if (!def || !psb || !ext || !cv || !bad || !uses || !c64 || !skip || !exk || !head) goto done;
    uint32_t t_u32 = 0, t_u64 = 0, vec[5] = {0}, pvec[5] = {0}, c0 = 0; size_t fn0 = 0, ty0 = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff; if (!wc || i + wc > nw) goto done;
        if (!fn0) {
            if (!ty0 && op >= 19 && op <= 39) ty0 = i;   // the first type: the annotations end here
            if (op == OpTypeInt && wc == 4 && !w[i + 3]) { if (w[i + 2] == 32 && !t_u32) t_u32 = w[i + 1]; if (w[i + 2] == 64 && !t_u64) t_u64 = w[i + 1]; }
            if (op == OpTypeVector && wc == 4 && t_u32 && w[i + 2] == t_u32 && w[i + 3] >= 2 && w[i + 3] <= 4 && !vec[w[i + 3]]) vec[w[i + 3]] = w[i + 1];
            if (op == OpTypePointer && wc == 4 && w[i + 2] == SCPSB && w[i + 1] < bound) psb[w[i + 1]] = w[i + 3];
            if (op == OpConstant && wc >= 4 && w[i + 2] < bound) {
                if (wc == 4 && w[i + 1] == t_u32 && !w[i + 3] && !c0) c0 = w[i + 2];
                if (wc == 5 && w[i + 1] == t_u64) { c64[w[i + 2]] = 1; cv[w[i + 2]] = w[i + 3] | (uint64_t)w[i + 4] << 32; }
            }
        }
        if (op == OpFunction && !fn0) fn0 = i;
        if (fn0 && wc >= 4 && (op == OpConvertUToPtr || op == OpLoad || op == OpIAdd) && w[i + 2] < bound) def[w[i + 2]] = (uint32_t)i;
        i += wc;
    }
    if (!fn0 || !ty0 || !t_u32) goto done;
    for (uint32_t t = 2; t <= 4; t++) for (uint32_t p = 0; p < bound && vec[t]; p++) if (psb[p] == vec[t]) { pvec[t] = p; break; }
#define OPOF(id) ((id) < bound && def[id] ? (w[def[id]] & 0xffff) : 0)
    // pointers made from an integer and used other than as a load's pointer
    for (size_t i = fn0; i < nw; i += w[i] >> 16) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        for (uint32_t j = 1; j < wc; j++) { uint32_t x = w[i + j]; if (OPOF(x) != OpConvertUToPtr || def[x] == i) continue; if (!(op == OpLoad && j == 3)) bad[x] = 1; else if (uses[x] < 2) uses[x]++; }
    }
    // runs of word loads at base + 4k
    if (flags & VKA_PSB_VEC && t_u64) {
        g = calloc(bound, sizeof *g); if (!g) goto done;
        for (size_t i = fn0; i < nw; i += w[i] >> 16) {
            if ((w[i] & 0xffff) != OpConvertUToPtr || (w[i] >> 16) != 4) continue;
            uint32_t p0 = w[i + 2], B = w[i + 3]; size_t l = i + 4;
            if (bad[p0] || uses[p0] != 1 || skip[p0] || head[p0] || psb[w[i + 1]] != t_u32 || l >= nw || (w[l] & 0xffff) != OpLoad || w[l + 1] != t_u32 || w[l + 3] != p0) continue;
            uint32_t sp[4] = {0}, sv[4] = {0}; int steps = 0;
            for (size_t j = l + (w[l] >> 16); j < nw && steps < 96; j += w[j] >> 16, steps++) {
                uint32_t op = w[j] & 0xffff; if (stops_run(op)) break;
                if (op != OpConvertUToPtr || (w[j] >> 16) != 4) continue;
                uint32_t p = w[j + 2], a = w[j + 3]; size_t lj = j + 4;
                if (bad[p] || uses[p] != 1 || skip[p] || head[p] || psb[w[j + 1]] != t_u32 || OPOF(a) != OpIAdd || w[def[a] + 1] != t_u64) continue;
                uint32_t x = w[def[a] + 3], y = w[def[a] + 4], c = x == B ? y : y == B ? x : 0;
                if (!c || c >= bound || !c64[c] || cv[c] % 4 || cv[c] < 4 || cv[c] > 12) continue;
                if (lj >= nw || (w[lj] & 0xffff) != OpLoad || w[lj + 1] != t_u32 || w[lj + 3] != p || (w[lj] >> 16) != (w[l] >> 16)) continue;
                if ((w[l] >> 16) > 4 && memcmp(&w[lj + 4], &w[l + 4], ((w[l] >> 16) - 4) * 4)) continue;   // the same memory operands as the head's load
                uint32_t k = (uint32_t)(cv[c] / 4); if (!sp[k]) { sp[k] = p; sv[k] = w[lj + 2]; }
            }
            uint32_t m = 0; while (m < 3 && sp[m + 1]) m++;
            if (!m) continue;
            grp_t *G = &g[ng]; G->p0 = p0; G->v0 = w[l + 2]; G->base = B; G->n = m + 1; G->ld = (uint32_t)l;
            if (!vec[G->n]) vec[G->n] = nx++;
            if (!pvec[G->n]) pvec[G->n] = nx++;
            G->vt = vec[G->n]; G->pt = pvec[G->n]; G->pv = nx++; G->vv = nx++;
            head[p0] = ++ng; ext[G->v0] = ng; exk[G->v0] = 0;
            for (uint32_t k = 1; k <= m; k++) { skip[sp[k]] = 1; ext[sv[k]] = ng; exk[sv[k]] = (uint8_t)k; }
            (*nvec)++;
        }
    }
    // the read-only blocks: one a pointee
    if (flags & VKA_PSB_RO) {
        for (size_t i = fn0; i < nw; i += w[i] >> 16) {
            if ((w[i] & 0xffff) != OpConvertUToPtr || (w[i] >> 16) != 4) continue;
            uint32_t p = w[i + 2], t, pt;
            if (head[p]) { t = g[head[p] - 1].vt; pt = g[head[p] - 1].pt; } else if (bad[p] || skip[p]) continue; else { pt = w[i + 1]; t = psb[pt]; }
            if (!t) continue;
            int k = 0; while (k < nro_t && ro[k].t != t) k++;
            if (k == nro_t) { if (nro_t == 16) continue; ro[nro_t].t = t; ro[nro_t].pt = pt; ro[nro_t].s = nx++; ro[nro_t].ps = nx++; nro_t++; }
            (*nro)++;
        }
        if (nro_t && !c0) c0 = nx++;
    }
    if (!*nvec && !*nro) goto done;
    // the module: decorations at the annotations' end, the new types before the first function, the functions rewritten
    putn(&o, w, 5);
    for (size_t i = 5; i < fn0; i += w[i] >> 16) {
        if (i == ty0) for (int k = 0; k < nro_t; k++) {
            E(&o, OpDecorate, ro[k].s, DecBlock); E(&o, OpMemberDecorate, ro[k].s, 0, DecOffset, 0); E(&o, OpMemberDecorate, ro[k].s, 0, DecNonWritable);
        }
        putn(&o, &w[i], w[i] >> 16);
    }
    for (uint32_t n = 2; n <= 4; n++) {
        int used = 0; for (uint32_t k = 0; k < ng; k++) if (g[k].n == n) used = 1;
        if (!used) continue;
        if (vec[n] >= bound) E(&o, OpTypeVector, vec[n], t_u32, n);
        if (pvec[n] >= bound) E(&o, OpTypePointer, pvec[n], SCPSB, vec[n]);
    }
    for (int k = 0; k < nro_t; k++) { E(&o, OpTypeStruct, ro[k].s, ro[k].t); E(&o, OpTypePointer, ro[k].ps, SCPSB, ro[k].s); }
    if (nro_t && c0 >= bound) E(&o, OpConstant, t_u32, c0, 0);
    for (size_t i = fn0; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (op == OpConvertUToPtr && wc == 4) {
            uint32_t p = w[i + 2];
            if (skip[p]) continue;
            uint32_t pt = w[i + 1], id = p, a = w[i + 3];
            const grp_t *G = head[p] ? &g[head[p] - 1] : NULL;
            if (G) { pt = G->pt; id = G->pv; a = G->base; }
            int k = -1; if (flags & VKA_PSB_RO && (G || !bad[p])) { uint32_t t = G ? G->vt : psb[pt]; for (int r = 0; r < nro_t; r++) if (ro[r].t == t) k = r; }
            if (k >= 0) { uint32_t q = nx++; E(&o, OpConvertUToPtr, ro[k].ps, q, a); E(&o, OpAccessChain, pt, id, q, c0); }
            else E(&o, OpConvertUToPtr, pt, id, a);
            if (G) {   // the vector load where the run's first pointer was, with the first load's memory operands
                put(&o, (wc = w[G->ld] >> 16) << 16 | OpLoad); put(&o, G->vt); put(&o, G->vv); put(&o, G->pv); for (uint32_t j = 4; j < wc; j++) put(&o, w[G->ld + j]);
            }
            continue;
        }
        if (op == OpLoad && wc >= 4 && w[i + 2] < bound && ext[w[i + 2]]) { const grp_t *G = &g[ext[w[i + 2]] - 1]; E(&o, OpCompositeExtract, t_u32, w[i + 2], G->vv, exk[w[i + 2]]); continue; }
        putn(&o, &w[i], wc);
    }
    if (o.oom) goto done;
    o.w[3] = nx; res = o.w; o.w = NULL; *out_nw = o.n;
done:
#undef OPOF
    free(def); free(psb); free(ext); free(cv); free(bad); free(uses); free(c64); free(skip); free(exk); free(head); free(g); free(o.w);
    if (!res) { *nvec = 0; *nro = 0; }
    return res;
}
