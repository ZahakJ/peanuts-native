// PEANUTS(plus): raw global memory loads of a vertex shader through one pool lookup per base pointer (DM_VK_GMEM_FAST, vka_shader.c gmem_words).
// Why: a guest global load whose address the shader read from memory goes through the GlobalToStorage load helper (or a run function of vk_android_spv.py
// cache_raw_loads), which looks the address up in the pool table (the entry chosen last, a 2 MiB chunk's hint, else a 13-step search) and adds its pool's delta.
// Turnip inlines every call with its branches and its search loop: Ocarina of Time's sky layers' vertex shaders make 70 such calls, 64 of them at one pointer
// the shader loaded plus a computed offset, and came out at 14,400-15,500 instructions with 79-81 hardware loops, up to 761 spill loads, 48 registers, 4 waves
// (plus33, DM_VK_SH_STATS). With no lookup at all the probe's vertex shader ran in a third of the time (docs/reference/shaders.md, Raw global memory loads one
// block each on Turnip).
// What: the entry function becomes a dispatcher of two copies of itself. The fast copy looks each base pointer up once, right after the shader loads it (the hint,
// else the search), and each call at that pointer plus an offset becomes a 64-bit range check against that entry, a select of the translated address or the
// table's sink (entry 0, words 6-7: 8 KiB the host keeps for accesses out of every pool) and plain loads: no branch, no loop; a call out of its entry's range
// notes a miss. The original copy runs after it only when it missed, so every value the shader keeps is the helpers' (the outputs are written anew: the library
// starts each output at (0, 0, 0, 1); Private variables the entry function writes are set back to their initial values first). Calls whose base is not one loaded
// pointer, or whose vector result is used other than by component, stay calls.
// Not for: a module with more than one entry point or not a vertex shader, one whose entry function writes memory, uses atomics, barriers, subgroup operations,
// image writes, kills or calls other functions than the load helpers, or a base whose loads are in a loop header. The table is the binding the library's
// reflection names DMSH_VK_KIND_GMEM_MAP
#include "vka_spvgmem.h"
#include "../nvn/dmsh_abi.h"   // PEANUTS(plus): the table's layout (vka_spv_gdelta)
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

enum { OpUConvert = 113, OpISub = 130 };   // PEANUTS(plus): vka_spv_gdelta
enum { OpName = 5, OpLine = 8, OpExtInst = 12, OpEntryPoint = 15, OpCapability = 17, OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeVector = 23,
       OpTypePointer = 32, OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43, OpConstantNull = 46, OpFunction = 54, OpFunctionParameter = 55,
       OpFunctionEnd = 56, OpFunctionCall = 57, OpVariable = 59, OpLoad = 61, OpStore = 62, OpCopyMemory = 63, OpCopyMemorySized = 64, OpAccessChain = 65,
       OpInBoundsAccessChain = 66, OpDecorate = 71, OpVectorShuffle = 79, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpCompositeInsert = 82,
       OpCopyObject = 83, OpImageWrite = 99, OpConvertUToPtr = 120, OpBitcast = 124, OpIAdd = 128, OpIMul = 132, OpIEqual = 170, OpINotEqual = 171,
       OpUGreaterThanEqual = 174, OpULessThan = 176, OpULessThanEqual = 178, OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168, OpSelect = 169,
       OpShiftRightLogical = 194, OpShiftLeftLogical = 196, OpBitwiseOr = 197, OpBitwiseAnd = 199, OpEmitVertex = 218, OpEndStreamPrimitive = 221,
       OpControlBarrier = 224, OpMemoryBarrier = 225, OpAtomicLoad = 227, OpAtomicXor = 242, OpPhi = 245, OpLoopMerge = 246, OpSelectionMerge = 247,
       OpLabel = 248, OpBranch = 249, OpBranchConditional = 250, OpSwitch = 251, OpKill = 252, OpReturn = 253, OpReturnValue = 254, OpGroupAll = 261,
       OpGroupSMax = 276, OpGroupNonUniformElect = 333, OpGroupNonUniformQuadSwap = 366, OpDecorateId = 332, OpTerminateInvocation = 4416,
       OpSubgroupBallotKHR = 4421, OpSubgroupReadInvocationKHR = 4432, OpDemoteToHelperInvocation = 5380, OpDecorateString = 5632 };
enum { SCPrivate = 6, SCFunction = 7, SCOutput = 3, SCPhysicalStorageBuffer = 5349, DecDescriptorSet = 34, DecBinding = 33, CapInt64 = 11 };

typedef struct { uint32_t *w; size_t n, cap; int oom; } ob;
static void put(ob *o, uint32_t x) {
    if (o->oom) return;
    if (o->n == o->cap) { size_t c = o->cap ? 2 * o->cap : 4096; uint32_t *p = realloc(o->w, c * 4); if (!p) { o->oom = 1; return; } o->w = p; o->cap = c; }
    o->w[o->n++] = x;
}
static void emit(ob *o, uint32_t op, const uint32_t *a, size_t n) { put(o, (uint32_t)(n + 1) << 16 | op); for (size_t i = 0; i < n; i++) put(o, a[i]); }
#define E(o, op, ...) emit(o, op, (const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}) / 4)
static void putn(ob *o, const uint32_t *x, size_t n) { for (size_t i = 0; i < n; i++) put(o, x[i]); }

typedef struct {
    const uint32_t *w; size_t nw; uint32_t next;
    uint32_t *def;     // id → word offset of its defining instruction (0: none)
    ob gl;             // global declarations added (before the first function)
    size_t fn0;        // word offset of the first OpFunction
} mod;
static uint32_t fresh(mod *m) { return m->next++; }
static uint32_t op_at(const mod *m, uint32_t id) { return id && id < m->w[3] && m->def[id] ? m->w[m->def[id]] & 0xffff : 0; }
static uint32_t ty_of(const mod *m, uint32_t id) { return id && id < m->w[3] && m->def[id] ? m->w[m->def[id] + 1] : 0; }   // (a typed instruction's result type)
// A declaration of the module (in the original or the ones added) whose words after the opcode match: the result at position r of those words
static uint32_t find_decl(const mod *m, uint32_t op, const uint32_t *a, size_t n, size_t r) {
    for (size_t i = 5; i < m->fn0; i += m->w[i] >> 16) {
        if ((m->w[i] & 0xffff) != op || (m->w[i] >> 16) != n + 1) continue;
        int same = 1; for (size_t k = 0; k < n; k++) if (k != r && m->w[i + 1 + k] != a[k]) { same = 0; break; }
        if (same) return m->w[i + 1 + r];
    }
    for (size_t i = 0; i < m->gl.n; i += m->gl.w[i] >> 16) {
        if ((m->gl.w[i] & 0xffff) != op || (m->gl.w[i] >> 16) != n + 1) continue;
        int same = 1; for (size_t k = 0; k < n; k++) if (k != r && m->gl.w[i + 1 + k] != a[k]) { same = 0; break; }
        if (same) return m->gl.w[i + 1 + r];
    }
    return 0;
}
static uint32_t decl(mod *m, uint32_t op, uint32_t *a, size_t n, size_t r) {   // found or added; a[r] is the result slot
    uint32_t id = find_decl(m, op, a, n, r);
    if (id) return id;
    a[r] = fresh(m); emit(&m->gl, op, a, n); return a[r];
}
static uint32_t t_int(mod *m, uint32_t width, uint32_t sign) { uint32_t a[] = {0, width, sign}; return decl(m, OpTypeInt, a, 3, 0); }
static uint32_t t_bool(mod *m) { uint32_t a[] = {0}; return decl(m, OpTypeBool, a, 1, 0); }
static uint32_t t_vec(mod *m, uint32_t c, uint32_t n) { uint32_t a[] = {0, c, n}; return decl(m, OpTypeVector, a, 3, 0); }
static uint32_t t_ptr(mod *m, uint32_t sc, uint32_t p) { uint32_t a[] = {0, sc, p}; return decl(m, OpTypePointer, a, 3, 0); }
static uint32_t c_u(mod *m, uint32_t ty, uint32_t v) { uint32_t a[] = {ty, 0, v}; return decl(m, OpConstant, a, 3, 1); }
static uint32_t c_u64(mod *m, uint32_t ty, uint64_t v) { uint32_t a[] = {ty, 0, (uint32_t)v, (uint32_t)(v >> 32)}; return decl(m, OpConstant, a, 4, 1); }
static uint32_t c_bool(mod *m, uint32_t ty, int v) { uint32_t a[] = {ty, 0}; return decl(m, v ? OpConstantTrue : OpConstantFalse, a, 2, 1); }
static uint32_t c_null(mod *m, uint32_t ty) { uint32_t a[] = {ty, 0}; return decl(m, OpConstantNull, a, 2, 1); }

static int no_result(uint32_t op) {   // instructions without a result id (the others: [type, result] at words 1-2, or a result at word 1 below)
    return op == 0 || (op >= 2 && op <= 6) || op == 8 || op == 10 || (op >= 14 && op <= 17) || op == 39 || op == OpFunctionEnd || op == OpStore ||
           op == OpCopyMemory || op == OpCopyMemorySized || (op >= OpDecorate && op <= 75 && op != 73) || op == OpImageWrite || (op >= 218 && op <= 225) ||
           op == 228 || (op >= 246 && op <= 257) || op == 317 || (op >= 330 && op <= 332) || op == 4416 || op == 5380 || op == 5364 || op == 5365 || op == 5632 || op == 5633;
}
static int result_only(uint32_t op) { return op == 7 || op == 11 || (op >= OpTypeVoid && op <= 38) || op == 73 || op == OpLabel || op == 322 || op == 327; }
// Whether word j (1-based after the opcode word) of instruction x (len words) of a function body is an id (else a literal)
static int is_id(const uint32_t *x, uint32_t len, uint32_t j) {
    uint32_t op = x[0] & 0xffff;
    switch (op) {
    case OpExtInst: return j != 4;
    case OpCompositeExtract: return j <= 3;
    case OpCompositeInsert: case OpVectorShuffle: return j <= 4;
    case OpLoad: return j <= 3;
    case OpStore: case OpCopyMemory: return j <= 2;
    case OpCopyMemorySized: return j <= 3;
    case OpVariable: return j != 3;
    case OpSelectionMerge: return j == 1;
    case OpLoopMerge: return j <= 2;
    case OpBranchConditional: return j <= 3;
    case OpSwitch: return j <= 2 || (j % 2 == 0);
    case OpLine: return j == 1;
    case OpDecorate: return j == 1;
    default: break;
    }
    if ((op >= 87 && op <= 98) || (op >= 305 && op <= 316)) {   // image instructions: the operands mask after the coordinate (and the Dref or component)
        uint32_t mask = (op == 89 || op == 90 || op == 93 || op == 94 || op == 96 || op == 97 || op == 307 || op == 308 || op == 311 || op == 312 || op == 314 || op == 315) ? 6 : 5;
        return j != mask;
    }
    if (op == OpImageWrite) return j != 4;
    (void)len;
    return 1;
}

typedef struct { uint32_t plo, phi; size_t at; uint32_t blk; uint32_t start, end, delta, valid; } grp;   // at: word offset of the instruction it is looked up before
typedef struct { size_t at; uint32_t r, ty, lo, hi, n, blk, fn; int g; } site;
// A load helper's words beyond the one it returns: the translator's 128-bit global load returns word 0 and leaves words 1-3 in a Private array the caller reads
// (GlobalToStorage: [var][idx] = word c of the helper's own load; 0 there when the address is in no pool)
typedef struct { uint32_t fid, nout, words; uint32_t cty[3], var[3], idx[3], c[3]; } hinfo;   // g: group, -1 a call kept

// The pool entry index of address a (u64 id) by the table's search, unrolled: 13 steps of two table reads and a select, no loop (entries sorted by start, unused
// ones at ~0; entry 0 empty). → the index (a uint id)
// PEANUTS(plus): mode 2, a base pointer kept in a Function variable (the translator's registers): a load of a variable the function stores exactly once, the store's
// block dominating the call's, reads the stored value; the tracing goes on through it (Ocarina of Time's task shader 99280b7b8aae78df: its meshlet pointer is loaded
// from a storage buffer into a register, then read for each of its eight raw loads)
typedef struct { size_t ma, me; uint32_t bound, *lab, *succ, *soff; int nb; uint32_t *bix; uint32_t *vst_n, *vst_val, *vst_blk; } fcfg;
static void cfg_free(fcfg *c) { free(c->lab); free(c->succ); free(c->soff); free(c->bix); free(c->vst_n); free(c->vst_val); free(c->vst_blk); memset(c, 0, sizeof *c); }
static int cfg_build(fcfg *c, const uint32_t *w, size_t ma, size_t me, uint32_t bound) {   // 1 = built
    memset(c, 0, sizeof *c); c->ma = ma; c->me = me; c->bound = bound;
    int nb = 0; size_t nsucc = 0;
    for (size_t i = ma; i < me; i += w[i] >> 16) { uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpLabel) nb++;
        if (op == OpBranch) nsucc += 1; else if (op == OpBranchConditional) nsucc += 2; else if (op == OpSwitch) nsucc += (len - 2) / 2 + 1; }
    c->lab = calloc((size_t)nb + 1, sizeof *c->lab); c->soff = calloc((size_t)nb + 2, sizeof *c->soff); c->succ = calloc(nsucc + 1, sizeof *c->succ);
    c->bix = calloc(bound, sizeof *c->bix); c->vst_n = calloc(bound, sizeof *c->vst_n); c->vst_val = calloc(bound, sizeof *c->vst_val); c->vst_blk = calloc(bound, sizeof *c->vst_blk);
    if (!c->lab || !c->soff || !c->succ || !c->bix || !c->vst_n || !c->vst_val || !c->vst_blk) return 0;
    int b = -1; size_t ns = 0; uint32_t cur = 0;
    for (size_t i = ma; i < me; i += w[i] >> 16) { uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpLabel) { b++; c->lab[b] = cur = w[i + 1]; if (cur < bound) c->bix[cur] = (uint32_t)b + 1; c->soff[b] = (uint32_t)ns; continue; }
        if (op == OpBranch) c->succ[ns++] = w[i + 1];
        else if (op == OpBranchConditional) { c->succ[ns++] = w[i + 2]; c->succ[ns++] = w[i + 3]; }
        else if (op == OpSwitch) { c->succ[ns++] = w[i + 2]; for (uint32_t j = 4; j < len; j += 2) c->succ[ns++] = w[i + j]; }
        else if (op == OpStore && w[i + 1] < bound) { c->vst_n[w[i + 1]]++; c->vst_val[w[i + 1]] = w[i + 2]; c->vst_blk[w[i + 1]] = cur; }
        else if ((op == OpAccessChain || op == OpInBoundsAccessChain || op == 67 /* OpPtrAccessChain */) && len >= 4 && w[i + 3] < bound) c->vst_n[w[i + 3]] += 100;   // (written through a part: not one store)
        else if (op == OpFunctionCall || op == OpCopyMemory || op == OpCopyMemorySized) for (uint32_t j = 1; j < len; j++) if (w[i + j] < bound) c->vst_n[w[i + j]] += 100;
    }
    c->nb = b + 1; c->soff[c->nb] = (uint32_t)ns;
    return 1;
}
static int cfg_dom(const fcfg *c, uint32_t a, uint32_t b) {   // block a dominates block b: b cannot be reached from the first block without a
    if (a == b) return 1;
    if (!c->nb || a >= c->bound || b >= c->bound || !c->bix[a] || !c->bix[b]) return 0;
    if (c->lab[0] == a) return 1;
    uint8_t *seen = calloc((size_t)c->nb, 1); int *q = malloc((size_t)c->nb * sizeof *q); if (!seen || !q) { free(seen); free(q); return 0; }
    int h = 0, t = 0, ia = (int)c->bix[a] - 1, ib = (int)c->bix[b] - 1, hit = 0; seen[0] = 1; q[t++] = 0;
    while (h < t && !hit) { int x = q[h++];
        for (uint32_t k = c->soff[x]; k < c->soff[x + 1]; k++) { uint32_t s = c->succ[k]; if (s >= c->bound || !c->bix[s]) continue; int y = (int)c->bix[s] - 1;
            if (y == ia || seen[y]) continue; if (y == ib) { hit = 1; break; } seen[y] = 1; q[t++] = y; } }
    free(seen); free(q);
    return !hit;
}
typedef struct { mod *m; ob *o; uint32_t tu, tl, tb, v2, puni, table, cmem; } emit_ctx;
static uint32_t search(emit_ctx *c, uint32_t a) {
    mod *m = c->m; ob *o = c->o; uint32_t lo = c_u(m, c->tu, 0), U1 = c_u(m, c->tu, 1), U8 = c_u(m, c->tu, 8);
    for (uint32_t step = 4096; step; step >>= 1) {
        uint32_t mid = fresh(m), mi = fresh(m), p0 = fresh(m), s0 = fresh(m), mi1 = fresh(m), p1 = fresh(m), s1 = fresh(m), sv = fresh(m), s = fresh(m), le = fresh(m), nl = fresh(m);
        E(o, OpIAdd, c->tu, mid, lo, c_u(m, c->tu, step)); E(o, OpIMul, c->tu, mi, mid, U8);
        E(o, OpAccessChain, c->puni, p0, c->table, c->cmem, mi); E(o, OpLoad, c->tu, s0, p0); E(o, OpIAdd, c->tu, mi1, mi, U1); E(o, OpAccessChain, c->puni, p1, c->table, c->cmem, mi1); E(o, OpLoad, c->tu, s1, p1);
        E(o, OpCompositeConstruct, c->v2, sv, s0, s1); E(o, OpBitcast, c->tl, s, sv); E(o, OpULessThanEqual, c->tb, le, s, a); E(o, OpSelect, c->tu, nl, le, mid, lo);
        lo = nl;
    }
    return lo;
}
// Entry e's start, end and delta (u64 ids)
static void entry_words(emit_ctx *c, uint32_t e, uint32_t v[3]) {
    mod *m = c->m; ob *o = c->o; uint32_t ei = fresh(m), wv[6];
    E(o, OpIMul, c->tu, ei, e, c_u(m, c->tu, 8));
    for (int k = 0; k < 6; k++) {
        uint32_t ix = k ? fresh(m) : ei, pp = fresh(m); wv[k] = fresh(m);
        if (k) E(o, OpIAdd, c->tu, ix, ei, c_u(m, c->tu, (uint32_t)k));
        E(o, OpAccessChain, c->puni, pp, c->table, c->cmem, ix); E(o, OpLoad, c->tu, wv[k], pp);
    }
    for (int k = 0; k < 3; k++) { uint32_t vv = fresh(m); v[k] = fresh(m); E(o, OpCompositeConstruct, c->v2, vv, wv[2 * k], wv[2 * k + 1]); E(o, OpBitcast, c->tl, v[k], vv); }
}
uint32_t *vka_spv_gmem_fast(const uint32_t *w, size_t nw, uint32_t set, uint32_t binding, int mode, size_t *out_nw, vka_gmem_stats *st, char *err, size_t errn) {
    vka_gmem_stats sink_st; if (!st) st = &sink_st;
    memset(st, 0, sizeof *st); if (err && errn) err[0] = 0;
#define FAIL(...) do { if (err) snprintf(err, errn, __VA_ARGS__); goto done; } while (0)
#define QUIET() goto done
    mod M = {w, nw, 0, NULL, {0}, 0}; mod *m = &M;
    uint32_t *res = NULL, *mapS = NULL, *mapF = NULL, *blk = NULL, *tailof = NULL; size_t ntail = 0; grp *gs = NULL; site *ss = NULL; int ng = 0, ns = 0;   // tailof: pairs (a split block's label, its last block)
    ob out = {0}, fast = {0}, slow = {0};
    uint8_t *helper = NULL; hinfo *hi_ = NULL; int nhi = 0;
    fcfg cfg; memset(&cfg, 0, sizeof cfg); int have_cfg = 0;   // PEANUTS(plus): mode 2's variables stored once (below)
    if (nw < 5 || w[0] != 0x07230203 || !w[3] || w[3] > 0x400000) { if (err) snprintf(err, errn, "not a SPIR-V module"); return NULL; }
    uint32_t bound = w[3]; m->next = bound;
    m->def = calloc(bound, sizeof *m->def); helper = calloc(bound, 1); blk = calloc(bound, sizeof *blk);
    if (!m->def || !helper || !blk) FAIL("out of memory");
    // declarations: definitions, the entry point, the table, the capabilities
    uint32_t entry = 0, nentry = 0, table = 0, int64 = 0; size_t ep_at = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || len > nw - i) FAIL("bad instruction at word %zu", i);
        if (op == OpFunction && !m->fn0) m->fn0 = i;
        uint32_t r = result_only(op) ? (len >= 2 ? w[i + 1] : 0) : !no_result(op) && len >= 3 ? w[i + 2] : 0;
        if (r && r < bound && !m->def[r]) m->def[r] = (uint32_t)i;
        if (op == OpEntryPoint) { nentry++; entry = len >= 3 ? w[i + 2] : 0; ep_at = i; if (w[i + 1] != 0 && (mode != 2 || (w[i + 1] != 4 && w[i + 1] != 5 && w[i + 1] != 5364 && w[i + 1] != 5365))) { QUIET(); } }   // (mode 2: vertex, fragment, compute; PEANUTS(plus): task and mesh, vka_memu)
        if (op == OpCapability && len >= 2 && w[i + 1] == CapInt64) int64 = 1;
        i += len;
    }
    if (nentry != 1 || !entry || !m->fn0) QUIET();
    if (!int64) FAIL("no Int64 capability");
    for (size_t i = 5; i < m->fn0; i += w[i] >> 16)
        if ((w[i] & 0xffff) == OpDecorate && (w[i] >> 16) == 4 && w[i + 2] == DecDescriptorSet && w[i + 3] == set)
            for (size_t k = 5; k < m->fn0; k += w[k] >> 16)
                if ((w[k] & 0xffff) == OpDecorate && (w[k] >> 16) == 4 && w[k + 1] == w[i + 1] && w[k + 2] == DecBinding && w[k + 3] == binding) table = w[i + 1];
    if (!table) QUIET();
    // functions: the entry (its range), the load helpers
    size_t ma = 0, me = 0;
    for (size_t f = m->fn0; f < nw;) {
        if ((w[f] & 0xffff) != OpFunction) { f += w[f] >> 16; continue; }
        size_t e = f; while (e < nw && (w[e] & 0xffff) != OpFunctionEnd) e += w[e] >> 16;
        if (e >= nw) FAIL("a function without its end");
        uint32_t fid = w[f + 2], rty = w[f + 1];
        if (fid == entry) { ma = f; me = e; }
        else {
            int np = 0, ok = 1, raw = 0, tab = 0; uint32_t pt[2] = {0, 0};
            for (size_t i = f + (w[f] >> 16); i < e; i += w[i] >> 16) {
                uint32_t op = w[i] & 0xffff;
                if (op == OpFunctionParameter) { if (np < 2) pt[np] = w[i + 1]; np++; }
                else if (op == OpConvertUToPtr) raw = 1;
                else if ((op == OpAccessChain || op == OpInBoundsAccessChain) && w[i + 3] == table) tab = 1;
                else if (op == OpFunctionCall || (op >= OpAtomicLoad && op <= OpAtomicXor) || op == OpImageWrite || op == OpControlBarrier || op == OpMemoryBarrier) ok = 0;
                else if (op == OpStore) { uint32_t pty = ty_of(m, w[i + 1]); if (op_at(m, pty) != OpTypePointer || (w[m->def[pty] + 2] != SCFunction && w[m->def[pty] + 2] != SCPrivate)) ok = 0; }
            }
            int r32 = op_at(m, rty) == OpTypeInt && w[m->def[rty] + 2] == 32;
            int rv = op_at(m, rty) == OpTypeVector && op_at(m, w[m->def[rty] + 2]) == OpTypeInt && w[m->def[w[m->def[rty] + 2]] + 2] == 32 && w[m->def[rty] + 3] <= 4;
            int p32 = np == 2 && op_at(m, pt[0]) == OpTypeInt && op_at(m, pt[1]) == OpTypeInt && w[m->def[pt[0]] + 2] == 32 && w[m->def[pt[1]] + 2] == 32;
            if (ok && raw && tab && p32 && (r32 || rv) && fid < bound) helper[fid] = 1;
        }
        f = e + (w[e] >> 16);
    }
    if (!ma) FAIL("no entry function");
    // PEANUTS(plus): the helpers' Private stores. A Private variable a helper stores to and some other function reads carries words of the helper's load to its caller
    // (Ocarina of Time b1f06157308e3b22's helper returns word 0 of a 16-byte load and leaves words 1-3 in such an array): the helper is taken only when each such
    // store is a component of its one physical load at a constant index of that array, or 0, and its result is that load's component 0; the fast code stores the
    // same words there. Without this the fast code left the array as it was: plus38's vertex shader read 0 for them and compiled to 99 instructions
    hi_ = calloc(64, sizeof *hi_);
    if (!hi_) FAIL("out of memory");
    for (size_t f = m->fn0; f < nw;) {
        if ((w[f] & 0xffff) != OpFunction) { f += w[f] >> 16; continue; }
        size_t e = f; while (e < nw && (w[e] & 0xffff) != OpFunctionEnd) e += w[e] >> 16;
        uint32_t fid = w[f + 2];
        if (fid < bound && helper[fid]) {
            hinfo H = {fid, 0, 1, {0}, {0}, {0}, {0}}; int ok = 1, nL = 0; uint32_t L = 0, Lw = 1;
            for (size_t i = f; i < e; i += w[i] >> 16)
                if ((w[i] & 0xffff) == OpLoad && op_at(m, w[i + 3]) == OpConvertUToPtr) { nL++; L = w[i + 2]; uint32_t lt = w[i + 1]; Lw = op_at(m, lt) == OpTypeVector ? w[m->def[lt] + 3] : 1; }
            for (size_t i = f; i < e && ok; i += w[i] >> 16) {
                if ((w[i] & 0xffff) != OpStore) continue;
                uint32_t p = w[i + 1], v = w[i + 2], root = p, idx = 0, cty = ty_of(m, p);
                if (op_at(m, p) == OpAccessChain || op_at(m, p) == OpInBoundsAccessChain) { size_t d = m->def[p]; root = w[d + 3]; if ((w[d] >> 16) == 5) idx = w[d + 4]; else root = 0; }
                if (op_at(m, root) != OpVariable || w[m->def[root] + 3] != SCPrivate) continue;
                int read = 0;   // does a function other than the helpers load it?
                for (size_t g = m->fn0, inh = 0; g < nw && !read; g += w[g] >> 16) {
                    uint32_t op = w[g] & 0xffff;
                    if (op == OpFunction) inh = w[g + 2] < bound && helper[w[g + 2]];
                    if (inh || op != OpLoad) continue;
                    uint32_t q = w[g + 3]; if (op_at(m, q) == OpAccessChain || op_at(m, q) == OpInBoundsAccessChain) q = w[m->def[q] + 3];
                    if (q == root) read = 1;
                }
                if (!read) continue;   // the helper's own cache
                if (nL != 1 || !idx || op_at(m, idx) != OpConstant) { ok = 0; break; }
                uint32_t c = 0, vv = v; while (op_at(m, vv) == OpBitcast || op_at(m, vv) == OpCopyObject) vv = w[m->def[vv] + 3];
                if (op_at(m, vv) == OpConstant || op_at(m, vv) == OpConstantNull) continue;   // (the no-pool path's 0)
                if (op_at(m, vv) != OpCompositeExtract || w[m->def[vv] + 3] != L || (w[m->def[vv]] >> 16) != 5) { ok = 0; break; }
                c = w[m->def[vv] + 4]; if (c == 0 || c >= Lw) { ok = 0; break; }
                uint32_t k = 0; while (k < H.nout && H.idx[k] != idx) k++;
                if (k == H.nout) { if (H.nout == 3) { ok = 0; break; } H.nout++; }
                else if (H.c[k] != c) { ok = 0; break; }
                H.cty[k] = cty; H.var[k] = root; H.idx[k] = idx; H.c[k] = c; if (c + 1 > H.words) H.words = c + 1;
            }
            if (ok && H.nout) {   // its result: component 0 of that load (or 0)
                for (size_t i = f; i < e && ok; i += w[i] >> 16) if ((w[i] & 0xffff) == OpReturnValue) {
                    uint32_t vv = w[i + 1]; while (op_at(m, vv) == OpBitcast || op_at(m, vv) == OpCopyObject) vv = w[m->def[vv] + 3];
                    uint32_t cand[16], nc = 0; cand[nc++] = vv;
                    if (op_at(m, vv) == OpLoad && op_at(m, w[m->def[vv] + 3]) == OpVariable) {   // (through a Function variable: every value stored to it)
                        nc = 0; for (size_t k = f; k < e; k += w[k] >> 16) if ((w[k] & 0xffff) == OpStore && w[k + 1] == w[m->def[vv] + 3]) { if (nc < 16) cand[nc++] = w[k + 2]; else ok = 0; }
                    }
                    for (uint32_t k = 0; k < nc && ok; k++) {
                        uint32_t x = cand[k]; while (op_at(m, x) == OpBitcast || op_at(m, x) == OpCopyObject) x = w[m->def[x] + 3];
                        if (op_at(m, x) == OpConstant || op_at(m, x) == OpConstantNull) continue;
                        if (!(op_at(m, x) == OpCompositeExtract && w[m->def[x] + 3] == L && w[m->def[x] + 4] == 0)) ok = 0;
                    }
                }
                if (op_at(m, w[f + 1]) != OpTypeInt) ok = 0;
            }
            if (!ok) helper[fid] = 0;
            else if (H.nout && nhi < 64) hi_[nhi++] = H;
            else if (H.nout) helper[fid] = 0;
        }
        f = e + (w[e] >> 16);
    }
    // PEANUTS(plus): mode 2, an entry function that only calls the shader's body (the library's task and mesh modules: main calls the translated body, which makes the
    // raw load calls): that body is the function rewritten, in place (one copy, nothing dispatches to it)
    if (mode == 2) {
        int ncall = 0; for (size_t i = ma + (w[ma] >> 16); i < me; i += w[i] >> 16) if ((w[i] & 0xffff) == OpFunctionCall && (w[i] >> 16) >= 4 && w[i + 3] < bound && helper[w[i + 3]]) ncall++;
        if (ncall < 4) {
            size_t ba = 0, be = 0; int best = 0;
            for (size_t f = m->fn0; f < nw;) {
                if ((w[f] & 0xffff) != OpFunction) { f += w[f] >> 16; continue; }
                size_t e = f; while (e < nw && (w[e] & 0xffff) != OpFunctionEnd) e += w[e] >> 16;
                int c = 0, np = 0; for (size_t i = f + (w[f] >> 16); i < e; i += w[i] >> 16) if ((w[i] & 0xffff) == OpFunctionParameter) np++;
                if (!np && w[f + 2] < bound && !helper[w[f + 2]]) for (size_t i = f + (w[f] >> 16); i < e; i += w[i] >> 16) if ((w[i] & 0xffff) == OpFunctionCall && (w[i] >> 16) >= 4 && w[i + 3] < bound && helper[w[i + 3]]) c++;
                if (c > best) { best = c; ba = f; be = e; }
                f = e + (w[e] >> 16);
            }
            if (best >= 4) { ma = ba; me = be; entry = w[ba + 2]; }
        }
    }
    // the entry function: blocks, what it may not do, its helper calls
    uint32_t cur = 0; size_t first_nonvar = 0; uint32_t first_label = 0;
    ss = calloc(nw / 6 + 1, sizeof *ss);
    if (!ss) FAIL("out of memory");
    for (size_t i = ma + (w[ma] >> 16); i < me; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpLabel) { cur = w[i + 1]; if (!first_label) first_label = cur; continue; }
        if (!first_nonvar && op != OpVariable && op != OpLine) first_nonvar = i;
        if ((op >= OpAtomicLoad && op <= OpAtomicXor) || op == OpImageWrite || op == OpControlBarrier || op == OpMemoryBarrier || op == OpKill || op == OpTerminateInvocation ||
            op == OpDemoteToHelperInvocation || (op >= OpEmitVertex && op <= OpEndStreamPrimitive) || (op >= OpGroupAll && op <= OpGroupSMax) ||
            (op >= OpGroupNonUniformElect && op <= OpGroupNonUniformQuadSwap) || (op >= OpSubgroupBallotKHR && op <= OpSubgroupReadInvocationKHR) || op == OpReturnValue ||
            (op >= 207 && op <= 215) || op == OpCopyMemory || op == OpCopyMemorySized) { if (mode != 2) QUIET(); }   // (mode 2 runs nothing twice: any of these may stay)
        if (op == OpStore && mode != 2) { uint32_t pty = ty_of(m, w[i + 1]); uint32_t sc = op_at(m, pty) == OpTypePointer ? w[m->def[pty] + 2] : 0; if (sc != SCFunction && sc != SCPrivate && sc != SCOutput) QUIET(); }
        if (op == OpFunctionCall) {
            if (len < 6 || w[i + 3] >= bound || !helper[w[i + 3]] || len != 6) { if (mode != 2) QUIET(); continue; }   // (mode 2: other calls stay calls)
            ss[ns].fn = w[i + 3]; ss[ns].blk = cur; ss[ns].at = i; ss[ns].ty = w[i + 1]; ss[ns].r = w[i + 2]; ss[ns].lo = w[i + 4]; ss[ns].hi = w[i + 5]; ss[ns].g = -1; ss[ns].n = 1; ns++;
        }
    }
    // the block of each instruction of the entry function (by word offset): tailof[k] for the k-th word is too much; keep the block label of each defining offset
    st->calls = (uint32_t)ns;
    if (ns < 4) QUIET();
    // the label of the block each result id of the entry function is defined in
    { uint32_t c = 0; for (size_t i = ma + (w[ma] >> 16); i < me; i += w[i] >> 16) { uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
          if (op == OpLabel) { c = w[i + 1]; continue; }
          if (!no_result(op) && !result_only(op) && len >= 3 && w[i + 2] < bound && m->def[w[i + 2]] == i) blk[w[i + 2]] = c; } }
    // each call's base pointer: the one loaded value (a load of a uniform, storage or push-constant pointer) the address words are sums of, through casts
    gs = calloc((size_t)ns + 1, sizeof *gs);
    if (!gs) FAIL("out of memory");
    have_cfg = mode == 2 && cfg_build(&cfg, w, ma, me, bound);   // PEANUTS(plus): (cfg_dom)
    for (int s = 0; s < ns; s++) {
        uint32_t leaf[2] = {0, 0}; int bad = 0;
        // a call in a loop header stays a call: a split would move the header's merge instruction away from the block the back edge enters
        for (size_t i = m->def[ss[s].blk]; i < me && !bad; i += w[i] >> 16) { if (i != m->def[ss[s].blk] && (w[i] & 0xffff) == OpLabel) break; if ((w[i] & 0xffff) == OpLoopMerge) bad = 1; }
        if (bad) continue;
        for (int h = 0; h < 2 && !bad; h++) {
            uint32_t stack[32], sp = 0, nleaf = 0; stack[sp++] = h ? ss[s].hi : ss[s].lo;
            while (sp && !bad) {
                uint32_t v = stack[--sp], op = op_at(m, v);
                if (op == OpBitcast || op == OpCopyObject) { if (sp < 32) stack[sp++] = w[m->def[v] + 3]; continue; }
                if (op == OpIAdd) { if (sp < 31) { stack[sp++] = w[m->def[v] + 3]; stack[sp++] = w[m->def[v] + 4]; } else bad = 1; continue; }
                if (op == OpLoad) {
                    uint32_t pty = ty_of(m, w[m->def[v] + 3]); uint32_t sc = op_at(m, pty) == OpTypePointer ? w[m->def[pty] + 2] : 99;
                    uint32_t pv = w[m->def[v] + 3];   // PEANUTS(plus): a variable stored once, the store dominating the call: its stored value
                    if (have_cfg && sc == SCFunction && pv < bound && op_at(m, pv) == OpVariable && cfg.vst_n[pv] == 1 && cfg_dom(&cfg, cfg.vst_blk[pv], ss[s].blk)) { if (sp < 32) stack[sp++] = cfg.vst_val[pv]; continue; }
                    if (sc == 2 || sc == 12 || sc == 9 || sc == 0) { if (nleaf++ == 0) leaf[h] = v; else bad = 1; }
                }
            }
            if (nleaf != 1) bad = 1;
        }
        if (bad || m->def[leaf[0]] < ma || m->def[leaf[0]] > me || m->def[leaf[1]] < ma || m->def[leaf[1]] > me || blk[leaf[0]] != blk[leaf[1]]) continue;
        // a vector result used only by component: how many words it reads
        uint32_t rty = ss[s].ty, n = 1;
        for (int k = 0; k < nhi; k++) if (hi_[k].fid == ss[s].fn) n = hi_[k].words;   // (its words left for the caller too)
        if (op_at(m, rty) == OpTypeVector) {
            int ok = 1; n = 0;
            for (size_t i = ma; i < me && ok; i += w[i] >> 16) {
                uint32_t len = w[i] >> 16;
                if (i == ss[s].at) continue;   // (its own definition)
                for (uint32_t j = 1; j < len; j++) if (w[i + j] == ss[s].r && is_id(&w[i], len, j)) {
                    if ((w[i] & 0xffff) == OpCompositeExtract && len == 5 && j == 3) { if (w[i + 4] + 1 > n) n = w[i + 4] + 1; }
                    else ok = 0;
                }
            }
            if (!ok || n > w[m->def[rty] + 3]) continue;
            if (!n) n = 1;
        }
        ss[s].n = n;
        int g = 0; while (g < ng && !(gs[g].plo == leaf[0] && gs[g].phi == leaf[1])) g++;
        if (g == ng) {
            uint32_t b = blk[leaf[0]];
            size_t at = m->def[leaf[0]] > m->def[leaf[1]] ? m->def[leaf[0]] : m->def[leaf[1]];
            at += w[at] >> 16;
            while (at < me && ((w[at] & 0xffff) == OpPhi || (w[at] & 0xffff) == OpVariable || (w[at] & 0xffff) == OpLine)) at += w[at] >> 16;
            if (at < first_nonvar) at = first_nonvar;
            // the block may not be a loop header
            int hdr = 0; for (size_t i = at; i < me && (w[i] & 0xffff) != OpLabel; i += w[i] >> 16) if ((w[i] & 0xffff) == OpLoopMerge) hdr = 1;
            if (hdr || at >= me) continue;
            gs[ng] = (grp){leaf[0], leaf[1], at, b, 0, 0, 0, 0}; ng++;
        }
        ss[s].g = g; st->sites++;
    }
    st->groups = (uint32_t)ng;
    if (st->sites < 4) { st->sites = 0; st->groups = 0; QUIET(); }
    // types and constants
    uint32_t tu = t_int(m, 32, 0), tl = t_int(m, 64, 0), tb = t_bool(m), v2 = t_vec(m, tu, 2);
    uint32_t tvoid = 0; { uint32_t a[] = {0}; tvoid = decl(m, OpTypeVoid, a, 1, 0); }
    uint32_t ppsb = t_ptr(m, SCPhysicalStorageBuffer, tu), pbool = t_ptr(m, SCPrivate, tb);
    uint32_t ctrue = c_bool(m, tb, 1), cfalse = c_bool(m, tb, 0);
    uint32_t U0 = c_u(m, tu, 0), U6 = c_u(m, tu, 6), U7 = c_u(m, tu, 7), U8 = c_u(m, tu, 8), U11 = c_u(m, tu, 11), U13 = c_u(m, tu, 13),
             U21 = c_u(m, tu, 21), U256 = c_u(m, tu, 256), U8191 = c_u(m, tu, 8191);
    // the table's word pointer type and member index, as the helpers' own access chains have them
    uint32_t puni = 0, cmem = 0;
    for (size_t i = m->fn0; i < nw && !puni; i += w[i] >> 16)
        if (((w[i] & 0xffff) == OpAccessChain || (w[i] & 0xffff) == OpInBoundsAccessChain) && (w[i] >> 16) == 6 && w[i + 3] == table) { puni = w[i + 1]; cmem = w[i + 4]; }
    if (!puni) FAIL("no access chain into the table");
    uint32_t miss = 0; if (mode != 2) { miss = fresh(m); E(&m->gl, OpVariable, pbool, miss, SCPrivate, cfalse); }
    // the entry function's ids, renamed for each copy
    mapS = calloc(bound, sizeof *mapS); mapF = calloc(bound, sizeof *mapF); tailof = calloc(2 * (2 * (size_t)ns + 1), sizeof *tailof);
    if (!mapS || !mapF || !tailof) FAIL("out of memory");
    for (size_t i = ma; i <= me; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16, r = 0;
        if (op == OpLabel) r = w[i + 1];
        else if (!no_result(op) && !result_only(op) && len >= 3 && w[i + 2] < bound && m->def[w[i + 2]] == i) r = w[i + 2];
        if (r && r < bound) { mapS[r] = fresh(m); mapF[r] = fresh(m); }
        if (i == me) break;
    }
    if (mode == 2) mapF[entry] = entry;
    uint32_t fslow = mapS[entry], ffast = mapF[entry];
    // Private variables the entry function stores to (set back to their first values before the original copy runs)
    uint32_t *pv = calloc(64, sizeof *pv); int npv = 0;
    if (!pv) FAIL("out of memory");
    for (size_t i = ma; i < me; i += w[i] >> 16) {
        if ((w[i] & 0xffff) != OpStore) continue;
        uint32_t p = w[i + 1];
        while (op_at(m, p) == OpAccessChain || op_at(m, p) == OpInBoundsAccessChain || op_at(m, p) == OpCopyObject) p = w[m->def[p] + 3];
        if (op_at(m, p) == OpVariable && w[m->def[p] + 3] == SCPrivate) {
            int seen = 0; for (int k = 0; k < npv; k++) if (pv[k] == p) seen = 1;
            if (!seen) { if (npv == 64) { free(pv); FAIL("too many Private variables"); } pv[npv++] = p; }
        }
    }
    uint32_t pvinit[64];
    for (int k = 0; k < npv; k++) { size_t d = m->def[pv[k]]; uint32_t pty = w[d + 1]; pvinit[k] = (w[d] >> 16) >= 5 ? w[d + 4] : c_null(m, w[m->def[pty] + 3]); }
    // the two copies
    for (int copy = mode == 2; copy < 2; copy++) {   // mode 2: the fast copy alone, with an exact fallback at each call
        ob *o = copy ? &fast : &slow; const uint32_t *mp = copy ? mapF : mapS;
        uint32_t cl = 0;   // the copy's current block label
        uint32_t sink = 0; size_t nmine = 0, *mine = calloc(5 * (size_t)ns + 8, sizeof *mine);   // the phis this copy adds (word offsets in o)
        if (!mine) FAIL("out of memory");
        emit_ctx cx = {m, o, tu, tl, tb, v2, puni, table, cmem};
        int si = 0;
        for (size_t i = ma; i <= me; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
            if (copy && i == first_nonvar) {   // the fast copy's own variables (in the first block, after the others) and the sink
                uint32_t a6 = fresh(m), a7 = fresh(m), s6 = fresh(m), s7 = fresh(m), sv = fresh(m); sink = fresh(m);
                E(o, OpAccessChain, puni, a6, table, cmem, U6); E(o, OpLoad, tu, s6, a6); E(o, OpAccessChain, puni, a7, table, cmem, U7); E(o, OpLoad, tu, s7, a7);
                E(o, OpCompositeConstruct, v2, sv, s6, s7); E(o, OpBitcast, tl, sink, sv);
            }
            if (copy) for (int g = 0; g < ng; g++) if (gs[g].at == i) {   // look the base pointer up: the hint, else the search (the block split around them)
                grp *G = &gs[g];
                uint32_t lo = mp[G->plo], hi = mp[G->phi], lou = lo, hiu = hi;
                if (ty_of(m, G->plo) != tu) { lou = fresh(m); E(o, OpBitcast, tu, lou, lo); }
                if (ty_of(m, G->phi) != tu) { hiu = fresh(m); E(o, OpBitcast, tu, hiu, hi); }
                uint32_t pv2 = fresh(m), a = fresh(m); E(o, OpCompositeConstruct, v2, pv2, lou, hiu); E(o, OpBitcast, tl, a, pv2);
                uint32_t t1 = fresh(m), t2 = fresh(m), chunk = fresh(m), hs = fresh(m), hm = fresh(m), h6 = fresh(m), hp = fresh(m), hw = fresh(m), eh = fresh(m),
                         nz = fresh(m), hc = fresh(m), eq = fresh(m), sm = fresh(m), k1 = fresh(m), hok = fresh(m);
                E(o, OpShiftLeftLogical, tu, t1, hiu, U11); E(o, OpShiftRightLogical, tu, t2, lou, U21); E(o, OpBitwiseOr, tu, chunk, t1, t2);
                E(o, OpBitwiseAnd, tu, hs, chunk, U8191); E(o, OpIMul, tu, hm, hs, U8); E(o, OpIAdd, tu, h6, hm, U6); E(o, OpAccessChain, puni, hp, table, cmem, h6); E(o, OpLoad, tu, hw, hp);
                E(o, OpBitwiseAnd, tu, eh, hw, U8191); E(o, OpINotEqual, tb, nz, eh, U0); E(o, OpShiftRightLogical, tu, hc, hw, U13); E(o, OpIEqual, tb, eq, hc, chunk);
                E(o, OpULessThan, tb, sm, hiu, U256); E(o, OpLogicalAnd, tb, k1, nz, eq); E(o, OpLogicalAnd, tb, hok, k1, sm);
                uint32_t Ls = fresh(m), Mg = fresh(m), head = cl;
                E(o, OpSelectionMerge, Mg, 0); E(o, OpBranchConditional, hok, Mg, Ls);
                E(o, OpLabel, Ls); uint32_t es = search(&cx, a); E(o, OpBranch, Mg);
                E(o, OpLabel, Mg);
                uint32_t e = fresh(m), v[3];
                mine[nmine++] = o->n; E(o, OpPhi, tu, e, eh, head, es, Ls);
                entry_words(&cx, e, v);
                uint32_t g1 = fresh(m), g2 = fresh(m), ok = fresh(m);
                E(o, OpULessThanEqual, tb, g1, v[0], a); E(o, OpULessThan, tb, g2, a, v[1]); E(o, OpLogicalAnd, tb, ok, g1, g2);
                G->start = v[0]; G->end = v[1]; G->delta = v[2]; G->valid = ok;
                tailof[2 * ntail] = cl; tailof[2 * ntail + 1] = Mg; ntail++; cl = Mg;
            }
            if (op == OpFunction) { uint32_t x[5]; memcpy(x, &w[i], sizeof x); x[2] = copy ? ffast : fslow; putn(o, x, 5); continue; }
            if (op == OpLabel) { cl = mp[w[i + 1]]; E(o, OpLabel, cl); continue; }
            // a call of a grouped site: the range check, the select and the loads
            while (si < ns && ss[si].at < i) si++;
            if (copy && si < ns && ss[si].at == i && ss[si].g >= 0) {
                site *S = &ss[si]; grp *G = &gs[S->g];
                uint32_t lo = mp[S->lo] ? mp[S->lo] : S->lo, hi = mp[S->hi] ? mp[S->hi] : S->hi, lou = lo, hiu = hi;
                if (ty_of(m, S->lo) != tu) { lou = fresh(m); E(o, OpBitcast, tu, lou, lo); }
                if (ty_of(m, S->hi) != tu) { hiu = fresh(m); E(o, OpBitcast, tu, hiu, hi); }
                uint32_t av = fresh(m), a = fresh(m), ge = fresh(m), ae = fresh(m), le = fresh(m), k1 = fresh(m), inr = fresh(m), pa = fresh(m), p = fresh(m);
                E(o, OpCompositeConstruct, v2, av, lou, hiu); E(o, OpBitcast, tl, a, av);
                E(o, OpUGreaterThanEqual, tb, ge, a, G->start); E(o, OpIAdd, tl, ae, a, c_u64(m, tl, 4ull * S->n)); E(o, OpULessThanEqual, tb, le, ae, G->end);
                E(o, OpLogicalAnd, tb, k1, ge, le); E(o, OpLogicalAnd, tb, inr, G->valid, k1);
                E(o, OpIAdd, tl, pa, a, G->delta); E(o, OpSelect, tl, p, inr, pa, sink);
                uint32_t wd[4];
                for (uint32_t k = 0; k < S->n; k++) {
                    uint32_t pk = k ? fresh(m) : p, ptr = fresh(m); wd[k] = fresh(m);
                    if (k) E(o, OpIAdd, tl, pk, p, c_u64(m, tl, 4ull * k));
                    E(o, OpConvertUToPtr, ppsb, ptr, pk); E(o, OpLoad, tu, wd[k], ptr, 2, 4);
                }
                if (mode == 2) {   // out of the base's entry: each word looked up by itself (the search, as the helper finds it), 0 in no pool
                    uint32_t FB = fresh(m), Mx = fresh(m), head = cl, fb[4];
                    E(o, OpSelectionMerge, Mx, 0); E(o, OpBranchConditional, inr, Mx, FB);
                    E(o, OpLabel, FB);
                    int wide = 0; for (int k = 0; k < nhi; k++) if (hi_[k].fid == S->fn) wide = 1;
                    if (wide) {   // a 16-byte helper: one lookup of its address (start <= a < end, as it checks), every word through that entry's delta
                        uint32_t e0 = search(&cx, a), v[3]; entry_words(&cx, e0, v);
                        uint32_t g1 = fresh(m), g2 = fresh(m), ok = fresh(m), pd = fresh(m), pp = fresh(m);
                        E(o, OpULessThanEqual, tb, g1, v[0], a); E(o, OpULessThan, tb, g2, a, v[1]); E(o, OpLogicalAnd, tb, ok, g1, g2);
                        E(o, OpIAdd, tl, pd, a, v[2]); E(o, OpSelect, tl, pp, ok, pd, sink);
                        for (uint32_t k = 0; k < S->n; k++) {
                            uint32_t pk = k ? fresh(m) : pp, ptr = fresh(m), ld = fresh(m); if (k) E(o, OpIAdd, tl, pk, pp, c_u64(m, tl, 4ull * k));
                            E(o, OpConvertUToPtr, ppsb, ptr, pk); E(o, OpLoad, tu, ld, ptr, 2, 4); fb[k] = fresh(m); E(o, OpSelect, tu, fb[k], ok, ld, U0);
                        }
                    }
                    for (uint32_t k = 0; k < S->n && !wide; k++) {
                        uint32_t ak = k ? fresh(m) : a; if (k) E(o, OpIAdd, tl, ak, a, c_u64(m, tl, 4ull * k));
                        uint32_t ek = search(&cx, ak), v[3]; entry_words(&cx, ek, v);
                        uint32_t g1 = fresh(m), a4 = fresh(m), g2 = fresh(m), ok = fresh(m), pd = fresh(m), pp = fresh(m), ptr = fresh(m), ld = fresh(m);
                        E(o, OpULessThanEqual, tb, g1, v[0], ak); E(o, OpIAdd, tl, a4, ak, c_u64(m, tl, 4)); E(o, OpULessThanEqual, tb, g2, a4, v[1]); E(o, OpLogicalAnd, tb, ok, g1, g2);
                        E(o, OpIAdd, tl, pd, ak, v[2]); E(o, OpSelect, tl, pp, ok, pd, sink); E(o, OpConvertUToPtr, ppsb, ptr, pp); E(o, OpLoad, tu, ld, ptr, 2, 4);
                        fb[k] = fresh(m); E(o, OpSelect, tu, fb[k], ok, ld, U0);
                    }
                    E(o, OpBranch, Mx);
                    E(o, OpLabel, Mx);
                    for (uint32_t k = 0; k < S->n; k++) { uint32_t ph = fresh(m); mine[nmine++] = o->n; E(o, OpPhi, tu, ph, wd[k], head, fb[k], FB); wd[k] = ph; }
                    tailof[2 * ntail] = cl; tailof[2 * ntail + 1] = Mx; ntail++; cl = Mx;
                }
                uint32_t rty = S->ty, r = mp[S->r];
                if (op_at(m, rty) == OpTypeInt) {
                    if (rty == tu) E(o, OpCopyObject, rty, r, wd[0]); else E(o, OpBitcast, rty, r, wd[0]);
                } else {
                    uint32_t ct = w[m->def[rty] + 2], nc = w[m->def[rty] + 3], comp[4];
                    for (uint32_t k = 0; k < nc; k++) {
                        if (k >= S->n) comp[k] = c_null(m, ct);
                        else if (ct == tu) comp[k] = wd[k];
                        else { comp[k] = fresh(m); E(o, OpBitcast, ct, comp[k], wd[k]); }
                    }
                    uint32_t x[6] = {rty, r, comp[0], comp[1], comp[2], comp[3]}; emit(o, OpCompositeConstruct, x, 2 + nc);
                }
                for (int k = 0; k < nhi; k++) if (hi_[k].fid == S->fn)   // the words the helper leaves for its caller
                    for (uint32_t j = 0; j < hi_[k].nout; j++) { uint32_t ch = fresh(m); E(o, OpAccessChain, hi_[k].cty[j], ch, hi_[k].var[j], hi_[k].idx[j]); E(o, OpStore, ch, wd[hi_[k].c[j]]); }
                if (mode != 2) { uint32_t m0 = fresh(m), nn = fresh(m), m1 = fresh(m);
                                 E(o, OpLoad, tb, m0, miss); E(o, OpLogicalNot, tb, nn, inr); E(o, OpLogicalOr, tb, m1, m0, nn); E(o, OpStore, miss, m1); }
                continue;
            }
            // any other instruction: renamed (its ids defined in the entry function, not its literals)
            put(o, w[i]);
            for (uint32_t j = 1; j < len; j++) { uint32_t x = w[i + j]; put(o, x < bound && mp[x] && is_id(&w[i], len, j) ? mp[x] : x); }
            if (i == me) break;
        }
        if (copy) {   // a phi whose parent block was split names the split's last block
            size_t mk = 0;
            for (size_t i = 0; i < o->n; i += o->w[i] >> 16)
                if (mk < nmine && mine[mk] == i) mk++;   // (the phis made here name their own blocks)
                else if ((o->w[i] & 0xffff) == OpPhi) for (uint32_t j = 4; j < (o->w[i] >> 16); j += 2)
                    for (size_t t = 0; t < ntail; t++) if (tailof[2 * t] == o->w[i + j]) o->w[i + j] = tailof[2 * t + 1];   // (in order: a block split twice ends in the second's)
        }
        free(mine);
    }
    if (fast.oom || slow.oom || m->gl.oom) FAIL("out of memory");
    // the module: up to the first function (the entry point's interface with the miss flag from SPIR-V 1.4; decorations and names of the entry function's ids
    // for its copies), the declarations added, the other functions, the dispatcher, the two copies
    int v14 = w[1] >= 0x00010400;
    putn(&out, w, 5);
    for (size_t i = 5; i < m->fn0;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (i == ep_at && v14 && mode != 2) { put(&out, (len + 1) << 16 | op); putn(&out, &w[i + 1], len - 1); put(&out, miss); i += len; continue; }
        if ((op == OpDecorate || op == OpName || op == OpDecorateId || op == OpDecorateString) && len >= 2 && w[i + 1] < bound && mapS[w[i + 1]] && w[i + 1] != entry) {
            if (mode != 2) { put(&out, w[i]); put(&out, mapS[w[i + 1]]); putn(&out, &w[i + 2], len - 2); }
            if (op != OpName || mode == 2) { put(&out, w[i]); put(&out, mapF[w[i + 1]]); putn(&out, &w[i + 2], len - 2); }
            i += len; continue;
        }
        putn(&out, &w[i], len); i += len;
    }
    putn(&out, m->gl.w, m->gl.n);
    for (size_t i = m->fn0; i < nw;) {
        if (i == ma) { i = me + (w[me] >> 16); continue; }
        putn(&out, &w[i], w[i] >> 16); i += w[i] >> 16;
    }
    if (mode != 2) {
        uint32_t L0 = fresh(m), x = fresh(m), mv = fresh(m), Ls = fresh(m), y = fresh(m), Le = fresh(m);
        putn(&out, &w[ma], 5);
        E(&out, OpLabel, L0); E(&out, OpStore, miss, cfalse); E(&out, OpFunctionCall, tvoid, x, ffast); E(&out, OpLoad, tb, mv, miss);
        E(&out, OpSelectionMerge, Le, 0); E(&out, OpBranchConditional, mv, Ls, Le);
        E(&out, OpLabel, Ls);
        for (int k = 0; k < npv; k++) E(&out, OpStore, pv[k], pvinit[k]);
        E(&out, OpFunctionCall, tvoid, y, fslow); E(&out, OpBranch, Le);
        E(&out, OpLabel, Le); E(&out, OpReturn); E(&out, OpFunctionEnd);
    }
    putn(&out, slow.w, slow.n); putn(&out, fast.w, fast.n);
    (void)ctrue;
    free(pv);
    if (out.oom) FAIL("out of memory");
    out.w[3] = m->next;
    res = out.w; out.w = NULL; *out_nw = out.n;
done:
    cfg_free(&cfg);   // PEANUTS(plus)
    free(hi_); free(m->def); free(helper); free(blk); free(gs); free(ss); free(mapS); free(mapF); free(tailof); free(m->gl.w); free(out.w); free(fast.w); free(slow.w);
    return res;
#undef FAIL
#undef QUIET
}

// PEANUTS(plus) begin: the raw load helpers through one constant delta (DM_VK_GDELTA, vka_gdelta.c). Every placed segment is also bound into one sparse buffer over the
// whole guest block at its guest offset, so guest address a is GPU address a + D for any placed page (and an unbound page reads 0, Turnip's strict non-resident reads).
// Each load helper's body becomes: a = (high << 32) | low; in = a - G < P (and the last word too); the words loaded from a + D (or the table's sink) and taken only when
// in, else 0 as the helper gives for no pool. G, D and P come from the table's last entry (words 2-3, 4-5 and 7 in pages; its start stays ~0 so no search finds it,
// and the host leaves that entry out of the pool list): one module for every run, whatever address the driver gives the sparse buffer. The store helpers and anything
// that is not a load helper keep the table. A helper whose Private words (the 16-byte load's words 1-3) do not have the one shape the fast rewrite takes stays as it is
uint32_t *vka_spv_gdelta(const uint32_t *w, size_t nw, uint32_t set, uint32_t binding, size_t *out_nw, uint32_t *nrew, vka_gdelta_stats *st, char *err, size_t errn) {
    vka_gdelta_stats st0; if (!st) st = &st0; memset(st, 0, sizeof *st); uint8_t *rawf = NULL, *shaped = NULL;
    if (err && errn) err[0] = 0;
    if (nrew) *nrew = 0;
#define FAIL(...) do { if (err) snprintf(err, errn, __VA_ARGS__); goto done; } while (0)
#define QUIET() goto done
    mod M = {w, nw, 0, NULL, {0}, 0}; mod *m = &M;
    uint32_t *res = NULL; uint8_t *helper = NULL; hinfo *hi_ = NULL; int nhi = 0; ob out = {0};
    if (nw < 5 || w[0] != 0x07230203 || !w[3] || w[3] > 0x400000) { if (err) snprintf(err, errn, "not a SPIR-V module"); return NULL; }
    uint32_t bound = w[3]; m->next = bound;
    m->def = calloc(bound, sizeof *m->def); helper = calloc(bound, 1); rawf = calloc(bound, 1); shaped = calloc(bound, 1);
    if (!m->def || !helper || !rawf || !shaped) FAIL("out of memory");
    uint32_t table = 0, int64 = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || len > nw - i) FAIL("bad instruction at word %zu", i);
        if (op == OpFunction && !m->fn0) m->fn0 = i;
        uint32_t r = result_only(op) ? (len >= 2 ? w[i + 1] : 0) : !no_result(op) && len >= 3 ? w[i + 2] : 0;
        if (r && r < bound && !m->def[r]) m->def[r] = (uint32_t)i;
        if (op == OpCapability && len >= 2 && w[i + 1] == CapInt64) int64 = 1;
        i += len;
    }
    if (!m->fn0) QUIET();
    for (size_t i = 5; i < m->fn0; i += w[i] >> 16)
        if ((w[i] & 0xffff) == OpDecorate && (w[i] >> 16) == 4 && w[i + 2] == DecDescriptorSet && w[i + 3] == set)
            for (size_t k = 5; k < m->fn0; k += w[k] >> 16)
                if ((w[k] & 0xffff) == OpDecorate && (w[k] >> 16) == 4 && w[k + 1] == w[i + 1] && w[k + 2] == DecBinding && w[k + 3] == binding) table = w[i + 1];
    if (!table) QUIET();
    if (!int64) FAIL("no Int64 capability");
    // the load helpers (as vka_spv_gmem_fast finds them)
    for (size_t f = m->fn0; f < nw;) {
        if ((w[f] & 0xffff) != OpFunction) { f += w[f] >> 16; continue; }
        size_t e = f; while (e < nw && (w[e] & 0xffff) != OpFunctionEnd) e += w[e] >> 16;
        if (e >= nw) FAIL("a function without its end");
        uint32_t fid = w[f + 2], rty = w[f + 1];
        int np = 0, ok = 1, raw = 0, tab = 0; uint32_t pt[2] = {0, 0};
        for (size_t i = f + (w[f] >> 16); i < e; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff;
            if (op == OpFunctionParameter) { if (np < 2) pt[np] = w[i + 1]; np++; }
            else if (op == OpConvertUToPtr) raw = 1;
            else if ((op == OpAccessChain || op == OpInBoundsAccessChain) && w[i + 3] == table) tab = 1;
            else if (op == OpFunctionCall || (op >= OpAtomicLoad && op <= OpAtomicXor) || op == OpImageWrite || op == OpControlBarrier || op == OpMemoryBarrier) ok = 0;
            else if (op == OpStore) { uint32_t pty = ty_of(m, w[i + 1]); if (op_at(m, pty) != OpTypePointer || (w[m->def[pty] + 2] != SCFunction && w[m->def[pty] + 2] != SCPrivate)) ok = 0; }
        }
        int r32 = op_at(m, rty) == OpTypeInt && w[m->def[rty] + 2] == 32;
        int rv = op_at(m, rty) == OpTypeVector && op_at(m, w[m->def[rty] + 2]) == OpTypeInt && w[m->def[w[m->def[rty] + 2]] + 2] == 32 && w[m->def[rty] + 3] <= 4;
        int p32 = np == 2 && op_at(m, pt[0]) == OpTypeInt && op_at(m, pt[1]) == OpTypeInt && w[m->def[pt[0]] + 2] == 32 && w[m->def[pt[1]] + 2] == 32;
        if (ok && raw && tab && p32 && (r32 || rv) && fid < bound) helper[fid] = shaped[fid] = 1;
        if (raw && tab && fid < bound) { rawf[fid] = 1; st->raw++; }
        f = e + (w[e] >> 16);
    }
    // their Private words read elsewhere (the same rule as vka_spv_gmem_fast: each a component of the helper's one load at a constant index, its result component 0)
    hi_ = calloc(256, sizeof *hi_);
    if (!hi_) FAIL("out of memory");
    for (size_t f = m->fn0; f < nw;) {
        if ((w[f] & 0xffff) != OpFunction) { f += w[f] >> 16; continue; }
        size_t e = f; while (e < nw && (w[e] & 0xffff) != OpFunctionEnd) e += w[e] >> 16;
        uint32_t fid = w[f + 2];
        if (fid < bound && helper[fid]) {
            hinfo H = {fid, 0, 1, {0}, {0}, {0}, {0}}; int ok = 1, nL = 0; uint32_t L = 0, Lw = 1;
            for (size_t i = f; i < e; i += w[i] >> 16)
                if ((w[i] & 0xffff) == OpLoad && op_at(m, w[i + 3]) == OpConvertUToPtr) { nL++; L = w[i + 2]; uint32_t lt = w[i + 1]; Lw = op_at(m, lt) == OpTypeVector ? w[m->def[lt] + 3] : 1; }
            for (size_t i = f; i < e && ok; i += w[i] >> 16) {
                if ((w[i] & 0xffff) != OpStore) continue;
                uint32_t p = w[i + 1], v = w[i + 2], root = p, idx = 0, cty = ty_of(m, p);
                if (op_at(m, p) == OpAccessChain || op_at(m, p) == OpInBoundsAccessChain) { size_t d = m->def[p]; root = w[d + 3]; if ((w[d] >> 16) == 5) idx = w[d + 4]; else root = 0; }
                if (op_at(m, root) != OpVariable || w[m->def[root] + 3] != SCPrivate) continue;
                int read = 0;
                for (size_t g = m->fn0, inh = 0; g < nw && !read; g += w[g] >> 16) {
                    uint32_t op = w[g] & 0xffff;
                    if (op == OpFunction) inh = w[g + 2] < bound && helper[w[g + 2]];
                    if (inh || op != OpLoad) continue;
                    uint32_t q = w[g + 3]; if (op_at(m, q) == OpAccessChain || op_at(m, q) == OpInBoundsAccessChain) q = w[m->def[q] + 3];
                    if (q == root) read = 1;
                }
                if (!read) continue;   // the helper's own cache (its kept entry): nobody else reads it
                // (plus46: any number of the helper's own loads, as the 16-byte helper with a per-word cold path has: the word a slot holds is read from a store of a
                // component of one of them; its other stores, values the cold path computed, are taken to be the same word)
                if (!idx || op_at(m, idx) != OpConstant) { ok = 0; break; }
                uint32_t vv = v; while (op_at(m, vv) == OpBitcast || op_at(m, vv) == OpCopyObject) vv = w[m->def[vv] + 3];
                if (op_at(m, vv) == OpConstant || op_at(m, vv) == OpConstantNull) continue;
                uint32_t c = UINT32_MAX;
                if (op_at(m, vv) == OpCompositeExtract && (w[m->def[vv]] >> 16) == 5) { uint32_t src = w[m->def[vv] + 3]; if (op_at(m, src) == OpLoad && op_at(m, w[m->def[src] + 3]) == OpConvertUToPtr) c = w[m->def[vv] + 4]; }
                if (c != UINT32_MAX && c >= 4) { ok = 0; break; }
                uint32_t k = 0; while (k < H.nout && !(H.idx[k] == idx && H.var[k] == root)) k++;
                if (k == H.nout) { if (H.nout == 3) { ok = 0; break; } H.nout++; H.c[k] = UINT32_MAX; }
                if (c != UINT32_MAX) { if (H.c[k] != UINT32_MAX && H.c[k] != c) { ok = 0; break; } H.c[k] = c; }
                H.cty[k] = cty; H.var[k] = root; H.idx[k] = idx;
            }
            for (uint32_t k = 0; k < H.nout && ok; k++) { if (H.c[k] == UINT32_MAX) ok = 0; else if (H.c[k] + 1 > H.words) H.words = H.c[k] + 1; }
            (void)L; (void)Lw; (void)nL;
            if (ok && H.nout && op_at(m, w[f + 1]) != OpTypeInt) ok = 0;
            if (!ok || nhi == 256) helper[fid] = 0;
            else hi_[nhi++] = H;
        }
        f = e + (w[e] >> 16);
    }
    for (uint32_t i = 0; i < bound; i++) { st->loads += helper[i]; st->rejected += shaped[i] && !helper[i]; }
    for (size_t i = m->fn0; i < nw; i += w[i] >> 16) if ((w[i] & 0xffff) == OpFunctionCall && (w[i] >> 16) >= 4 && w[i + 3] < bound) { uint32_t t = w[i + 3]; st->calls_delta += helper[t]; st->calls_table += rawf[t] && !helper[t]; }
    uint32_t tu = t_int(m, 32, 0), tl = t_int(m, 64, 0), tb = t_bool(m), v2 = t_vec(m, tu, 2), ppsb = t_ptr(m, SCPhysicalStorageBuffer, tu);
    uint32_t puni = 0, cmem = 0;
    for (size_t i = m->fn0; i < nw && !puni; i += w[i] >> 16)
        if (((w[i] & 0xffff) == OpAccessChain || (w[i] & 0xffff) == OpInBoundsAccessChain) && (w[i] >> 16) == 6 && w[i + 3] == table) { puni = w[i + 1]; cmem = w[i + 4]; }
    if (!puni) FAIL("no access chain into the table");
    const uint32_t LAST = (DMSH_GMEM_MAP_ENTRIES - 1) * (DMSH_GMEM_MAP_ENTRY / 4);
    uint32_t U0 = c_u(m, tu, 0), U6 = c_u(m, tu, 6), U7 = c_u(m, tu, 7), Wg0 = c_u(m, tu, LAST + 2), Wg1 = c_u(m, tu, LAST + 3), Wd0 = c_u(m, tu, LAST + 4), Wd1 = c_u(m, tu, LAST + 5),
             Wp = c_u(m, tu, LAST + 7), U12 = c_u(m, tu, 12);
    // the module: everything up to the first function, the declarations added, the functions (each load helper's body made anew)
    putn(&out, w, 5);
    // (decorations and names of ids the old bodies defined are left out: those ids are gone)
    uint8_t *dead = calloc(bound, 1); if (!dead) FAIL("out of memory");
    for (size_t f = m->fn0; f < nw;) {
        if ((w[f] & 0xffff) != OpFunction) { f += w[f] >> 16; continue; }
        size_t e = f; while (e < nw && (w[e] & 0xffff) != OpFunctionEnd) e += w[e] >> 16;
        if (w[f + 2] < bound && helper[w[f + 2]]) for (size_t i = f + (w[f] >> 16); i < e; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16; if (op == OpFunctionParameter) continue;
            uint32_t r = result_only(op) ? (len >= 2 ? w[i + 1] : 0) : !no_result(op) && len >= 3 ? w[i + 2] : 0; if (r && r < bound) dead[r] = 1; }
        f = e + (w[e] >> 16);
    }
    for (size_t i = 5; i < m->fn0;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == OpDecorate || op == OpName || op == OpDecorateId || op == OpDecorateString || op == 6 /*OpMemberName*/ || op == 72 /*OpMemberDecorate*/) && len >= 2 && w[i + 1] < bound && dead[w[i + 1]]) { i += len; continue; }
        putn(&out, &w[i], len); i += len;
    }
    free(dead);
    size_t gl_at = out.n;   // (the added declarations go here, once the bodies have added theirs)
    ob body = {0}; uint32_t n = 0;
    for (size_t f = m->fn0; f < nw;) {
        if ((w[f] & 0xffff) != OpFunction) { putn(&body, &w[f], w[f] >> 16); f += w[f] >> 16; continue; }
        size_t e = f; while (e < nw && (w[e] & 0xffff) != OpFunctionEnd) e += w[e] >> 16;
        uint32_t fid = w[f + 2], rty = w[f + 1];
        if (!(fid < bound && helper[fid])) { putn(&body, &w[f], e + (w[e] >> 16) - f); f = e + (w[e] >> 16); continue; }
        const hinfo *H = NULL; for (int k = 0; k < nhi; k++) if (hi_[k].fid == fid) H = &hi_[k];
        uint32_t nwords = op_at(m, rty) == OpTypeVector ? w[m->def[rty] + 3] : H && H->nout ? H->words : 1;
        putn(&body, &w[f], w[f] >> 16);
        uint32_t par[2] = {0, 0}; int np = 0;
        for (size_t i = f + (w[f] >> 16); i < e && (w[i] & 0xffff) == OpFunctionParameter; i += w[i] >> 16) { putn(&body, &w[i], w[i] >> 16); if (np < 2) par[np] = w[i + 2]; np++; }
        ob *o = &body;
        uint32_t L0 = fresh(m); E(o, OpLabel, L0);
        uint32_t lo = par[0], hi = par[1];
        if (ty_of(m, lo) != tu) { uint32_t x = fresh(m); E(o, OpBitcast, tu, x, lo); lo = x; }
        if (ty_of(m, hi) != tu) { uint32_t x = fresh(m); E(o, OpBitcast, tu, x, hi); hi = x; }
        uint32_t av = fresh(m), a = fresh(m); E(o, OpCompositeConstruct, v2, av, lo, hi); E(o, OpBitcast, tl, a, av);
        uint32_t wv[8]; const uint32_t ix[7] = {Wg0, Wg1, Wd0, Wd1, Wp, U6, U7};
        for (int k = 0; k < 7; k++) { uint32_t p = fresh(m); wv[k] = fresh(m); E(o, OpAccessChain, puni, p, table, cmem, ix[k]); E(o, OpLoad, tu, wv[k], p); }
        uint32_t gv = fresh(m), G = fresh(m), dv = fresh(m), D = fresh(m), sv = fresh(m), S = fresh(m), pl = fresh(m), P = fresh(m);
        E(o, OpCompositeConstruct, v2, gv, wv[0], wv[1]); E(o, OpBitcast, tl, G, gv);
        E(o, OpCompositeConstruct, v2, dv, wv[2], wv[3]); E(o, OpBitcast, tl, D, dv);
        E(o, OpCompositeConstruct, v2, sv, wv[5], wv[6]); E(o, OpBitcast, tl, S, sv);
        E(o, OpUConvert, tl, pl, wv[4]); E(o, OpShiftLeftLogical, tl, P, pl, U12);
        uint32_t off = fresh(m), offe = fresh(m), i0 = fresh(m), i1 = fresh(m), in = fresh(m), ga = fresh(m), base = fresh(m);
        E(o, OpISub, tl, off, a, G); E(o, OpIAdd, tl, offe, off, c_u64(m, tl, 4ull * (nwords - 1)));
        E(o, OpULessThan, tb, i0, off, P); E(o, OpULessThan, tb, i1, offe, P); E(o, OpLogicalAnd, tb, in, i0, i1);
        E(o, OpIAdd, tl, ga, a, D); E(o, OpSelect, tl, base, in, ga, S);
        uint32_t word[4] = {0};
        for (uint32_t k = 0; k < nwords && k < 4; k++) {
            uint32_t ad = base; if (k) { ad = fresh(m); E(o, OpIAdd, tl, ad, base, c_u64(m, tl, 4ull * k)); }
            uint32_t p = fresh(m), v = fresh(m); word[k] = fresh(m);
            E(o, OpConvertUToPtr, ppsb, p, ad); E(o, OpLoad, tu, v, p, 2 /*Aligned*/, 4); E(o, OpSelect, tu, word[k], in, v, U0);
        }
        if (H) for (uint32_t k = 0; k < H->nout; k++) {   // the words the helper leaves for its caller
            uint32_t et = w[m->def[H->cty[k]] + 3], val = word[H->c[k]], p = fresh(m);
            if (et != tu) { uint32_t x = fresh(m); E(o, OpBitcast, et, x, val); val = x; }
            E(o, OpAccessChain, H->cty[k], p, H->var[k], H->idx[k]); E(o, OpStore, p, val);
        }
        uint32_t ret = word[0];
        if (op_at(m, rty) == OpTypeVector) { uint32_t vt = t_vec(m, tu, nwords), cv = fresh(m); ob t = {0}; put(&t, (uint32_t)(3 + nwords) << 16 | OpCompositeConstruct); put(&t, vt); put(&t, cv); for (uint32_t k = 0; k < nwords; k++) put(&t, word[k]);
                                             putn(o, t.w, t.n); free(t.w); ret = cv; if (vt != rty) { uint32_t x = fresh(m); E(o, OpBitcast, rty, x, cv); ret = x; } }
        else if (rty != tu) { uint32_t x = fresh(m); E(o, OpBitcast, rty, x, ret); ret = x; }
        E(o, OpReturnValue, ret); E(o, OpFunctionEnd);
        n++;
        f = e + (w[e] >> 16);
    }
    int boom = body.oom;
    if (!n) { free(body.w); QUIET(); }
    putn(&out, m->gl.w, m->gl.n); (void)gl_at;
    putn(&out, body.w, body.n); free(body.w);
    if (out.oom || m->gl.oom || boom) FAIL("out of memory");
    out.w[3] = m->next;
    res = out.w; out.w = NULL; *out_nw = out.n; if (nrew) *nrew = n;
done:
    free(hi_); free(m->def); free(helper); free(m->gl.w); free(out.w); free(rawf); free(shaped);
    return res;
#undef FAIL
#undef QUIET
}
// PEANUTS(plus) end
