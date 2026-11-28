// PEANUTS(plus): reduced precision for pixel shaders (DM_VK_SH_RELAX, vka_shader.c relax_words). The Adreno runs 16-bit float arithmetic at twice the 32-bit rate and
// keeps a 16-bit value in half a register, so a pixel shader whose colour math is 16-bit runs with fewer instructions and more waves in flight. The translator writes
// every float as 32-bit, as Maxwell runs it. RelaxedPrecision on a result lets the driver compute it at 16 bits or more: Turnip's spirv_to_nir lowers such ALU ops
// to 16 bits (mediump_16bit_alu; IR3_SHADER_DEBUG=nofp16 turns that off in the driver), a 16-bit texture return where a sample result is relaxed, and the
// conversions between cancel along a chain; Qualcomm's driver takes it as GLSL's mediump.
// Which results (vka_spv_relax's modes):
//   1  values computed only from texels of colour samples (a sample whose result is read in more than one channel: a depth or single-channel read is left 32-bit),
//      from the guest's own half-float unpacks (the operands of HADD2 / HFMA2 the translator unpacks: 16-bit on the Switch too) and 8-bit unpacks, with float
//      constants up to 16384 and loads of uniform and storage buffers. Varyings (positions, coordinates) and everything mixed with them stay 32-bit
//   2  every float arithmetic result
// In both modes a value that reaches (through any chain of operations and the shader's register variables) a texture coordinate, LOD, gradient or offset, a
// comparison, a conversion to integer or a bit cast, a derivative, a write to memory, FragDepth, or a NoContraction result (vka_spv_precise_depth: depth that a
// later EQUAL test compares) stays 32-bit. Mode 1 is meant to be safe on any shader: texels of 8-bit, BCn, ASTC and half-float formats have no more precision
// than a half float, and the products stay in the colour range; mode 2 is for shaders checked by eye (fp16 world-space math loses the light positions)
#include "vka_spvrelax.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

enum { OpUndef = 1, OpString = 7, OpExtInstImport = 11, OpExtInst = 12, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypePointer = 32,
       OpTypeForwardPointer = 39, OpConstant = 43, OpConstantComposite = 44, OpConstantNull = 46, OpFunction = 54, OpFunctionParameter = 55, OpFunctionEnd = 56,
       OpFunctionCall = 57, OpVariable = 59, OpImageTexelPointer = 60, OpLoad = 61, OpStore = 62, OpCopyMemory = 63, OpCopyMemorySized = 64, OpAccessChain = 65,
       OpInBoundsAccessChain = 66, OpPtrAccessChain = 67, OpInBoundsPtrAccessChain = 70, OpDecorate = 71, OpMemberDecorate = 72, OpDecorationGroup = 73,
       OpGroupDecorate = 74, OpGroupMemberDecorate = 75, OpVectorShuffle = 79, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpCompositeInsert = 82,
       OpCopyObject = 83, OpVectorExtractDynamic = 77, OpVectorInsertDynamic = 78, OpSampledImage = 86, OpImage = 100, OpLoopMerge = 246, OpSelectionMerge = 247, OpKill = 252, OpReturn = 253, OpCompositeConstructReplicate = 4463, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88, OpImageWrite = 99, OpImageQueryFormat = 101, OpConvertFToU = 109,
       OpConvertFToS = 110, OpFConvert = 115, OpBitcast = 124, OpFNegate = 127, OpFAdd = 129, OpFSub = 131, OpFMul = 133, OpFDiv = 136, OpVectorTimesScalar = 142,
       OpDot = 148, OpIsNan = 156, OpUnordered = 163, OpSelect = 169, OpFOrdEqual = 180, OpFUnordGreaterThanEqual = 191, OpDPdx = 207, OpFwidthCoarse = 215,
       OpAtomicLoad = 227, OpAtomicXor = 242, OpPhi = 245, OpLabel = 248, OpBranch = 249, OpReturnValue = 254, OpImageSparseSampleImplicitLod = 305,
       OpImageSparseRead = 320, OpDecorateId = 332, OpDecorateString = 5632, OpMemberDecorateString = 5633 };
enum { DecRelaxedPrecision = 0, DecBuiltIn = 11, DecNoContraction = 42, BIFragCoord = 15, BIFragDepth = 22 };
enum { SCUniformConstant = 0, SCInput = 1, SCUniform = 2, SCOutput = 3, SCFunction = 7, SCPushConstant = 9, SCStorageBuffer = 12, SCPhysicalStorageBuffer = 5349 };
// GLSL.std.450
enum { G_Sin = 13, G_Cos = 14, G_Round = 1, G_RoundEven = 2, G_Trunc = 3, G_FAbs = 4, G_FSign = 6, G_Floor = 8, G_Ceil = 9, G_Fract = 10, G_Sqrt = 31, G_InverseSqrt = 32,
       G_Modf = 35, G_ModfStruct = 36, G_FMin = 37, G_FMax = 40, G_FClamp = 43, G_FMix = 46, G_Step = 48, G_SmoothStep = 49, G_Fma = 50, G_Frexp = 51,
       G_FrexpStruct = 52, G_Ldexp = 53, G_PackSnorm2x16 = 56, G_PackUnorm2x16 = 57, G_PackDouble2x32 = 59, G_UnpackHalf2x16 = 62, G_UnpackSnorm4x8 = 63,
       G_UnpackUnorm4x8 = 64, G_Length = 66, G_Distance = 67, G_Cross = 68, G_Normalize = 69, G_FaceForward = 70, G_Reflect = 71, G_InterpolateAtCentroid = 76,
       G_InterpolateAtOffset = 78, G_NMin = 79, G_NMax = 80, G_NClamp = 81 };
// value flags
enum { V_NEUTRAL = 1, V_TAINT = 2, V_HIGHP = 4, V_PRECISE = 8, V_UPTR = 16, V_FPTR = 32, V_DEC = 64, V_SEED = 128, V_DEPTHPTR = 256, V_CHAINED = 512, V_F32T = 1024, V_PICK = 2048, V_I32T = 4096, V_BOUND = 8192, V_FC = 16384, V_FCPTR = 32768 };

static int relax_ext(uint32_t e) {   // GLSL.std.450 instructions that may run at 16 bits
    switch (e) {
    case G_Round: case G_RoundEven: case G_Trunc: case G_FAbs: case G_FSign: case G_Floor: case G_Ceil: case G_Fract: case G_Sqrt: case G_InverseSqrt:
    case G_FMin: case G_FMax: case G_FClamp: case G_FMix: case G_Step: case G_SmoothStep: case G_Fma: case G_Length: case G_Distance: case G_Cross:
    case G_Normalize: case G_FaceForward: case G_Reflect: case G_NMin: case G_NMax: case G_NClamp: case G_UnpackHalf2x16: case G_UnpackSnorm4x8: case G_UnpackUnorm4x8: return 1;
    default: return 0;
    }
}
static int highp_ext(uint32_t e) {   // GLSL.std.450 instructions whose operands need their 32 bits
    return e == G_Modf || e == G_ModfStruct || e == G_Frexp || e == G_FrexpStruct || e == G_Ldexp || e == G_PackSnorm2x16 || e == G_PackUnorm2x16 ||
           e == G_PackDouble2x32 || (e >= G_InterpolateAtCentroid && e <= G_InterpolateAtOffset);
}
static int arith_op(uint32_t op) { return op == OpFNegate || op == OpFAdd || op == OpFSub || op == OpFMul || op == OpFDiv || op == OpVectorTimesScalar || op == OpDot || op == OpSelect; }
// Instructions without a result id (the rest of the function body carries [type, result] at words 1-2), and the declarations whose result is word 1
static int no_result(uint32_t op) {
    return op == 0 || (op >= 2 && op <= 6) || op == 8 || op == 10 || (op >= 14 && op <= 17) || op == OpTypeForwardPointer || op == OpFunctionEnd || op == OpStore ||
           op == OpCopyMemory || op == OpCopyMemorySized || (op >= OpDecorate && op <= 75 && op != OpDecorationGroup) || op == OpImageWrite || (op >= 218 && op <= 225) ||
           op == 228 || (op >= 246 && op <= 257) || op == 317 || (op >= 330 && op <= 332) || op == 4416 || op == 5380 || op == 5364 || op == 5365 ||
           op == OpDecorateString || op == OpMemberDecorateString;
}
static int result_only(uint32_t op) { return op == OpString || op == OpExtInstImport || (op >= 19 && op <= 38) || op == OpDecorationGroup || op == OpLabel || op == 322 || op == 327; }
static int image_op(uint32_t op) { return (op >= OpImageSampleImplicitLod && op <= OpImageWrite) || (op >= OpImageSparseSampleImplicitLod && op <= OpImageSparseRead) || op == 5283; }
static int preamble_op(uint32_t op) {   // what precedes the annotations: capabilities, extensions, imports, memory model, entry points, modes, debug
    return op == 17 || op == 10 || op == OpExtInstImport || op == 14 || op == 15 || op == 16 || op == 331 || (op >= 2 && op <= 7) || op == 330 || op == 8 || op == 317;
}

// The id operands of the instruction at w (len words) that has a result (first id operand at word 3; literals of the shapes below skipped). n = how many
static int id_operands(const uint32_t *w, uint32_t len, uint32_t *ids, int cap) {
    uint32_t op = w[0] & 0xffff; int n = 0; uint32_t from = 3, to = len;
    switch (op) {
    case OpExtInst: from = 5; break;
    case OpCompositeExtract: to = 4; break;
    case OpCompositeInsert: case OpVectorShuffle: to = 5; break;
    case OpVariable: from = 4; break;
    case OpLoad: to = 4; break;
    case OpConstant: case OpUndef: case OpConstantNull: return 0;
    default: break;
    }
    if (image_op(op) && len > 5) {   // the image operands mask at word 5 is a literal
        for (uint32_t j = 3; j < 5 && n < cap; j++) ids[n++] = w[j];
        from = 6;
    }
    for (uint32_t j = from; j < to && n < cap; j++) ids[n++] = w[j];
    return n;
}

// A float constant (or a vector of them) within [-16, 16]: a clamp to it bounds the result
static int bounded_const(const uint32_t *w, const uint32_t *def, const uint32_t *flag, uint32_t bound, uint32_t id) {
    if (id >= bound || !def[id] || !(flag[id] & 1)) return 0;
    uint32_t op = w[def[id]] & 0xffff, len = w[def[id]] >> 16;
    if (op == OpConstant && len >= 4) { float f; memcpy(&f, &w[def[id] + 3], 4); return f >= -16.f && f <= 16.f; }
    if (op == OpConstantComposite) { for (uint32_t j = 3; j < len; j++) if (!bounded_const(w, def, flag, bound, w[def[id] + j])) return 0; return 1; }
    return 0;
}
// Instructions whose float operands may be 16-bit as far as the instruction goes: float math, moves, composites, selects, loads, pointers (their indices aside)
static int transparent(uint32_t op, int glsl, uint32_t ext) {
    if (op == OpExtInst) return glsl && !highp_ext(ext);
    return op == OpFNegate || (op >= OpFAdd && op <= OpDot && op != 130 && op != 132 && op != 134 && op != 135 && op != 137 && op != 138 && op != 139) ||
           op == OpBitcast || op == OpCopyObject || (op >= OpVectorExtractDynamic && op <= OpCompositeInsert) || op == OpSelect || op == OpPhi || op == OpLoad ||
           op == OpVariable || (op >= OpAccessChain && op <= OpInBoundsPtrAccessChain) || op == OpSampledImage || op == OpImage || op == OpUndef ||
           op == OpFunctionParameter || op == OpCompositeConstructReplicate;
}
uint32_t *vka_spv_relax(const uint32_t *w, size_t nw, int mode, size_t *out_nw, vka_relax_stats *st, char *err, size_t errn) {
    vka_relax_stats sink; if (!st) st = &sink;
    memset(st, 0, sizeof *st);
    if (err && errn) err[0] = 0;
#define FAIL(...) do { if (err) snprintf(err, errn, __VA_ARGS__); goto done; } while (0)
    uint32_t *out = NULL, *flag = NULL, *def = NULL, *root = NULL, *sbeg = NULL, *sval = NULL, *queue = NULL; uint8_t *used = NULL;
    if (mode != 1 && mode != 2) { if (err) snprintf(err, errn, "mode %d", mode); return NULL; }
    if (nw < 5 || w[0] != 0x07230203 || !w[3] || w[3] > 0x400000) { if (err) snprintf(err, errn, "not a SPIR-V module"); return NULL; }
    uint32_t bound = w[3], glsl = 0; size_t body = 0, insert = 0;
    flag = calloc(bound, sizeof *flag); def = calloc(bound, sizeof *def); root = calloc(bound, sizeof *root); used = calloc(bound, 1);
    sbeg = calloc((size_t)bound + 1, sizeof *sbeg);
    if (!flag || !def || !root || !used || !sbeg) FAIL("out of memory");
    if (nw > 0xffffffffu) FAIL("module too large");
    // 1. declarations, decorations and each result's defining instruction (the first one: a definition precedes its uses)
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || len > nw - i) FAIL("bad instruction at word %zu", i);
        if (!insert && !preamble_op(op)) insert = i;
        if (op == OpFunction && !body) body = i;
        uint32_t r = 0;
        if (result_only(op)) { if (len >= 2) r = w[i + 1]; }
        else if (!no_result(op) && len >= 3) r = w[i + 2];
        if (r && r < bound && !def[r]) def[r] = (uint32_t)i;
        if (op == OpExtInstImport && len >= 3 && !strncmp((const char *)(w + i + 2), "GLSL.std.450", 4 * (len - 2))) glsl = w[i + 1];
        else if (op == OpTypeFloat && len >= 3 && w[i + 2] == 32 && w[i + 1] < bound) flag[w[i + 1]] |= V_F32T;
        else if (op == OpTypeInt && len >= 4 && w[i + 2] == 32 && w[i + 1] < bound) flag[w[i + 1]] |= V_I32T;
        else if (op == OpTypeVector && len >= 4 && w[i + 2] < bound && w[i + 1] < bound) flag[w[i + 1]] |= flag[w[i + 2]] & (V_F32T | V_I32T);
        else if (op == OpDecorate && len >= 3 && w[i + 1] < bound) {
            if (w[i + 2] == DecNoContraction) flag[w[i + 1]] |= V_PRECISE;
            else if (w[i + 2] == DecRelaxedPrecision) flag[w[i + 1]] |= V_DEC;
            else if (w[i + 2] == DecBuiltIn && len >= 4 && w[i + 3] == BIFragDepth) flag[w[i + 1]] |= V_DEPTHPTR;
            else if (w[i + 2] == DecBuiltIn && len >= 4 && w[i + 3] == BIFragCoord) flag[w[i + 1]] |= V_FCPTR;
        } else if (op == OpConstant && len >= 4 && w[i + 1] < bound && (flag[w[i + 1]] & (V_F32T | V_I32T)) && w[i + 2] < bound) {   // (an integer constant by its float bits: the translator's float registers kept as integers)
            float f; memcpy(&f, &w[i + 3], 4);
            if (isfinite(f) && fabsf(f) <= 16384.f) flag[w[i + 2]] |= V_NEUTRAL;
        } else if (op == OpConstantComposite && len >= 4 && w[i + 2] < bound && w[i + 1] < bound && (flag[w[i + 1]] & (V_F32T | V_I32T))) {
            int all = 1; for (uint32_t j = 3; j < len; j++) if (w[i + j] >= bound || !(flag[w[i + j]] & V_NEUTRAL)) all = 0;
            if (all) flag[w[i + 2]] |= V_NEUTRAL;
        } else if ((op == OpConstantNull || op == OpUndef) && len >= 3 && w[i + 2] < bound) flag[w[i + 2]] |= V_NEUTRAL;
        else if (op == OpVariable && len >= 4 && w[i + 2] < bound) {
            uint32_t sc = w[i + 3], v = w[i + 2];
            if (sc == SCUniform || sc == SCUniformConstant || sc == SCPushConstant || sc == SCStorageBuffer || sc == SCPhysicalStorageBuffer) flag[v] |= V_UPTR;
            else if (sc == SCFunction) { flag[v] |= V_FPTR; root[v] = v; }
        }
        i += len;
    }
    if (!body) FAIL("no function");
    for (uint32_t v = 1; v < bound; v++) if ((flag[v] & V_DEPTHPTR) && !def[v]) flag[v] &= ~(uint32_t)V_DEPTHPTR;
    // 2. pointers (into buffers, into register variables), loads of buffers, stores of register variables, the channels read of each sample
    size_t nstore = 0;
    for (size_t i = body; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain || op == OpPtrAccessChain || op == OpInBoundsPtrAccessChain || op == OpCopyObject) && len >= 4 && w[i + 2] < bound && w[i + 3] < bound) {
            uint32_t b = w[i + 3], r = w[i + 2];
            if (flag[b] & V_UPTR) flag[r] |= V_UPTR;
            if (flag[b] & V_FPTR) { flag[r] |= V_FPTR; root[r] = root[b]; if (op != OpCopyObject) flag[root[b]] |= V_CHAINED; }
            if (flag[b] & V_DEPTHPTR) flag[r] |= V_DEPTHPTR;
            if (flag[b] & V_FCPTR) flag[r] |= V_FCPTR;
        } else if (op == OpLoad && len >= 4 && w[i + 2] < bound && w[i + 3] < bound) {
            if (flag[w[i + 3]] & V_UPTR) flag[w[i + 2]] |= V_NEUTRAL;
            if (flag[w[i + 3]] & V_FCPTR) flag[w[i + 2]] |= V_FC;
        } else if (op == OpStore && len >= 3 && w[i + 1] < bound && (flag[w[i + 1]] & V_FPTR)) { sbeg[root[w[i + 1]]]++; nstore++; }
    }
    // the stores of each register variable, by its root: sval[sbeg[r] .. sbeg[r + 1])
    { uint32_t acc = 0; for (uint32_t v = 0; v <= bound; v++) { uint32_t c = v < bound ? sbeg[v] : 0; sbeg[v] = acc; acc += c; } }
    sval = malloc((nstore + 1) * sizeof *sval);
    uint32_t *fill = calloc(bound, sizeof *fill);
    if (!sval || !fill) { free(fill); FAIL("out of memory"); }
    for (size_t i = body; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpStore && len >= 3 && w[i + 1] < bound && (flag[w[i + 1]] & V_FPTR)) { uint32_t r = root[w[i + 1]]; sval[sbeg[r] + fill[r]++] = w[i + 2]; }
    }
    free(fill);
    // channels read of each vector: extracts and shuffles mark theirs (a shuffle's own reads first: the body backwards); any other use reads all
    {
        size_t *offs = malloc((nw + 1) * sizeof *offs); size_t no = 0;
        if (!offs) FAIL("out of memory");
        for (size_t i = body; i < nw; i += w[i] >> 16) offs[no++] = i;
        for (size_t k = no; k-- > 0;) {
            size_t i = offs[k]; uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
            if (no_result(op) || result_only(op) || len < 3) {   // stores, writes, branches: their ids are read whole
                for (uint32_t j = 1; j < len; j++) if (w[i + j] < bound) used[w[i + j]] = 0xff;
                continue;
            }
            if (op == OpCompositeExtract && len >= 5 && w[i + 3] < bound) { used[w[i + 3]] |= w[i + 4] < 8 ? (uint8_t)(1u << w[i + 4]) : 0xff; continue; }
            if (op == OpVectorShuffle && len >= 5 && w[i + 3] < bound && w[i + 4] < bound) {
                uint8_t mine = used[w[i + 2]]; uint32_t a = w[i + 3], b = w[i + 4], na = 0;
                const uint32_t *ta = def[a] && (w[def[a]] & 0xffff) != OpFunction ? &w[def[a] + 1] : NULL;   // a's type: its component count
                if (ta && *ta < bound && def[*ta] && (w[def[*ta]] & 0xffff) == OpTypeVector) na = w[def[*ta] + 3];
                for (uint32_t j = 5; j < len; j++) {
                    uint32_t c = w[i + j]; if (!(mine & (1u << ((j - 5) & 7)))) continue;
                    if (!na || c == 0xffffffffu) { used[a] = used[b] = 0xff; continue; }
                    if (c < na) used[a] |= (uint8_t)(1u << (c & 7)); else used[b] |= (uint8_t)(1u << ((c - na) & 7));
                }
                continue;
            }
            uint32_t ids[64]; int n = id_operands(&w[i], len, ids, 64);
            for (int j = 0; j < n; j++) if (ids[j] < bound) used[ids[j]] = 0xff;
        }
        free(offs);
    }
    // 3. 32-bit values: what reaches a coordinate, a comparison, a bit conversion, a derivative, memory, FragDepth or a precise result, through any operation
    queue = malloc((size_t)bound * sizeof *queue); size_t qn = 0;
    if (!queue) FAIL("out of memory");
#define HIGH(id) do { uint32_t h_ = (id); if (h_ < bound && !(flag[h_] & V_HIGHP)) { flag[h_] |= V_HIGHP; queue[qn++] = h_; } } while (0)
    for (uint32_t v = 1; v < bound; v++) if (flag[v] & V_PRECISE) HIGH(v);
    // Moves and float math pass precision through (a bit cast between float and integer registers too: the translator keeps a float in an integer register
    // variable through OpBitcast); every other use (integer math, comparisons, conversions, image operands, derivatives, calls, memory writes, branches) needs
    // its operands' 32 bits
    for (size_t i = body; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpStore) { if (len >= 3 && w[i + 1] < bound && (flag[w[i + 1]] & (V_UPTR | V_DEPTHPTR))) HIGH(w[i + 2]); continue; }
        if (op == OpLabel || op == OpBranch || op == OpSelectionMerge || op == OpLoopMerge || op == OpFunctionEnd || op == OpKill || op == OpReturn) continue;
        if (no_result(op) || result_only(op)) { for (uint32_t j = 1; j < len; j++) HIGH(w[i + j]); continue; }
        if (mode == 1 && ((op >= OpFOrdEqual && op <= OpFUnordGreaterThanEqual) || (op >= OpIsNan && op <= OpUnordered))) continue;   // a colour value compared: its threshold moves by its rounding
        if (len < 3) continue;
        if (transparent(op, len >= 5 ? w[i + 3] == glsl : 0, len >= 5 ? w[i + 4] : 0)) {
            if (op == OpSelect && len >= 4) HIGH(w[i + 3]);
            else if ((op == OpVectorExtractDynamic && len >= 5) || (op == OpVectorInsertDynamic && len >= 6)) HIGH(w[i + len - 1]);
            else if (op >= OpAccessChain && op <= OpInBoundsPtrAccessChain) for (uint32_t j = 4; j < len; j++) HIGH(w[i + j]);
            continue;
        }
        uint32_t ids[64]; int n = id_operands(&w[i], len, ids, 64);
        for (int j = 0; j < n; j++) HIGH(ids[j]);
    }
    for (size_t q = 0; q < qn; q++) {
        uint32_t id = queue[q]; if (!def[id] || def[id] < body) continue;
        size_t i = def[id]; uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpLoad && len >= 4 && w[i + 3] < bound) {
            uint32_t p = w[i + 3];
            if (flag[p] & V_FPTR) { uint32_t r = root[p]; for (uint32_t s = sbeg[r]; s < sbeg[r + 1]; s++) HIGH(sval[s]); }
            HIGH(p);
            continue;
        }
        if (op == OpVariable) continue;
        uint32_t ids[64]; int n = id_operands(&w[i], len, ids, 64);
        for (int j = 0; j < n; j++) HIGH(ids[j]);
    }
    // what is computed from the pixel's position (FragCoord), through any operation and register variable: a sample there reads a screen-space target (a
    // G-buffer, depth or a float target of positions), not a material's texture
    for (int it = 0, changed = 1; changed && it < 8; it++) {
        changed = 0;
        for (size_t i = body; i < nw; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
            if (op == OpStore && len >= 3 && w[i + 1] < bound && w[i + 2] < bound && (flag[w[i + 1]] & V_FPTR) && (flag[w[i + 2]] & V_FC) && !(flag[root[w[i + 1]]] & V_FC)) { flag[root[w[i + 1]]] |= V_FC; changed = 1; continue; }
            if (no_result(op) || result_only(op) || len < 4 || w[i + 2] >= bound || (flag[w[i + 2]] & V_FC)) continue;
            int fc = 0;
            if (op == OpLoad) fc = w[i + 3] < bound && (flag[w[i + 3]] & V_FPTR) && (flag[root[w[i + 3]]] & V_FC);
            else { uint32_t ids[64]; int n = id_operands(&w[i], len, ids, 64); for (int j = 0; j < n && !fc; j++) fc = ids[j] < bound && (flag[ids[j]] & V_FC) && !(flag[ids[j]] & V_FPTR); }
            if (fc) { flag[w[i + 2]] |= V_FC; changed = 1; }
        }
    }
    // colour samples: a float sample read in two channels or more (a depth texture read through a plain sample gives one) at a coordinate that is not computed from the
    // pixel's position
    for (size_t i = body; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op != OpImageSampleImplicitLod && op != OpImageSampleExplicitLod) || len < 5 || w[i + 1] >= bound || w[i + 2] >= bound || w[i + 4] >= bound) continue;
        int nch = 0; for (int c = 0; c < 8; c++) nch += (used[w[i + 2]] >> c) & 1;
        if ((flag[w[i + 1]] & V_F32T) && nch >= 2 && !(flag[w[i + 2]] & V_PRECISE) && !(flag[w[i + 4]] & V_FC)) flag[w[i + 2]] |= V_SEED;
    }
    // 4. mode 1: values of colour texels, half-float and 8-bit unpacks, constants and uniforms only (the least set closed under the operations above, through the
    // register variables whose every store is one: a variable also written through an access chain is not)
    if (mode == 1) {
        uint8_t *vt = calloc(bound, 1); if (!vt) FAIL("out of memory");
        for (int it = 0, changed = 1; changed && it < 64; it++) {
            changed = 0;
            for (size_t i = body; i < nw; i += w[i] >> 16) {
                uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
                if (no_result(op) || result_only(op) || len < 3) continue;
                uint32_t ty = w[i + 1], r = w[i + 2];
                if (r >= bound || ty >= bound || (flag[r] & (V_TAINT | V_PRECISE))) continue;
                int t = 0;
                if (op == OpImageSampleImplicitLod || op == OpImageSampleExplicitLod) t = (flag[r] & V_SEED) != 0;
                else if (op == OpExtInst && len >= 6 && w[i + 3] == glsl && (w[i + 4] == G_UnpackHalf2x16 || w[i + 4] == G_UnpackUnorm4x8 || w[i + 4] == G_UnpackSnorm4x8)) t = 1;
                else if (op == OpLoad && len >= 4 && w[i + 3] < bound && (flag[w[i + 3]] & V_FPTR)) t = vt[root[w[i + 3]]] == 1 && (flag[ty] & (V_F32T | V_I32T));
                else if ((op == OpBitcast || op == OpCopyObject) && len >= 4 && w[i + 3] < bound && (flag[ty] & (V_F32T | V_I32T))) t = (flag[w[i + 3]] & V_TAINT) != 0;
                else if ((flag[ty] & V_F32T) && (arith_op(op) || op == OpCompositeExtract || op == OpCompositeConstruct || op == OpVectorShuffle || op == OpCompositeInsert ||
                                                 op == OpCopyObject || op == OpPhi || (op == OpExtInst && len >= 5 && w[i + 3] == glsl && relax_ext(w[i + 4])))) {
                    uint32_t ids[64]; int n = 0, any = 0, all = 1;
                    if (op == OpSelect && len >= 6) { ids[n++] = w[i + 4]; ids[n++] = w[i + 5]; }
                    else if (op == OpPhi) { for (uint32_t j = 3; j < len && n < 64; j += 2) ids[n++] = w[i + j]; }
                    else n = id_operands(&w[i], len, ids, 64);
                    for (int j = 0; j < n; j++) { uint32_t f = ids[j] < bound ? flag[ids[j]] : 0; if (f & V_TAINT) any = 1; else if (!(f & V_NEUTRAL)) all = 0; }
                    if (op == OpFDiv && len >= 5 && w[i + 4] < bound && !(flag[w[i + 4]] & V_NEUTRAL)) all = 0;   // a colour divisor can overflow a half float
                    t = n && any && all;
                }
                // a result bounded whatever its operands (a unit vector, a saturated or clamped value, a sine): a colour-range value for what uses it, itself
                // computed as before (normalize's squared length overflows a half float from a length of 256)
                if (!t && (flag[ty] & V_F32T) && op == OpExtInst && len >= 6 && w[i + 3] == glsl) {
                    uint32_t x = w[i + 4]; int b = x == G_Normalize || x == G_Sin || x == G_Cos || x == G_Fract || x == G_FSign || x == G_Step || x == G_SmoothStep;
                    if ((x == G_NClamp || x == G_FClamp) && len >= 8) b = bounded_const(w, def, flag, bound, w[i + 6]) && bounded_const(w, def, flag, bound, w[i + 7]);
                    if (b) { flag[r] |= V_TAINT | V_BOUND; changed = 1; }
                    continue;
                }
                if (t) { flag[r] |= V_TAINT; changed = 1; }
            }
            for (uint32_t v = 1; v < bound; v++) {   // a register variable: every store a colour value (or neutral), one at least
                if (!(flag[v] & V_FPTR) || root[v] != v || vt[v] || sbeg[v] == sbeg[v + 1]) continue;
                if (flag[v] & V_CHAINED) { vt[v] = 2; continue; }
                int any = 0, all = 1;
                for (uint32_t s = sbeg[v]; s < sbeg[v + 1]; s++) { uint32_t f = sval[s] < bound ? flag[sval[s]] : 0; if (f & V_TAINT) any = 1; else if (!(f & V_NEUTRAL)) all = 0; }
                if (any && all) { vt[v] = 1; changed = 1; }
            }
        }
        free(vt);
    }
    // 5. the results to decorate
    size_t ndec = 0;
    for (size_t i = body; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (no_result(op) || result_only(op) || len < 3) continue;
        uint32_t ty = w[i + 1], r = w[i + 2];
        if (r >= bound || ty >= bound || !(flag[ty] & V_F32T)) continue;
        int ar = arith_op(op) || (op == OpExtInst && len >= 5 && w[i + 3] == glsl && relax_ext(w[i + 4]));
        int sample = op == OpImageSampleImplicitLod || op == OpImageSampleExplicitLod;
        if (ar && op != OpSelect && !(op == OpExtInst && w[i + 4] >= G_UnpackHalf2x16 && w[i + 4] <= G_UnpackUnorm4x8)) st->floats++;
        if (!ar && !sample) continue;
        if (flag[r] & (V_HIGHP | V_PRECISE | V_DEC)) { if (ar && (flag[r] & V_HIGHP)) st->highp++; continue; }
        int pick = sample ? (flag[r] & V_SEED) != 0 : mode == 2 || (flag[r] & (V_TAINT | V_BOUND)) == V_TAINT;
        if (!pick) continue;
        flag[r] |= V_PICK; ndec++;
        if (sample) st->samples++; else st->arith++;
    }
    if (!ndec) goto done;
    if (!insert || insert > body) FAIL("no place for the decorations");
    out = malloc((nw + 3 * ndec) * sizeof *out);
    if (!out) FAIL("out of memory");
    memcpy(out, w, insert * sizeof *out);
    size_t pos = insert;
    for (uint32_t v = 1; v < bound; v++) if (flag[v] & V_PICK) { out[pos++] = (3u << 16) | OpDecorate; out[pos++] = v; out[pos++] = DecRelaxedPrecision; }
    memcpy(out + pos, w + insert, (nw - insert) * sizeof *out);
    *out_nw = nw + 3 * ndec;
done:
    free(flag); free(def); free(root); free(used); free(sbeg); free(sval); free(queue);
    return out;
#undef FAIL
#undef HIGH
}

// PEANUTS(plus): GLSL.std.450 NMin / NMax / NClamp back to FMin / FMax / FClamp, in place (DM_VK_SH_FMINMAX). The library writes the N forms for Maxwell's FMNMX, which
// returns the other operand of a NaN (vk_android_spv.py precise_minmax); a driver whose own min / max already do (the Adreno's min.f / max.f) may still spend a NaN
// test and a select on each N form. → how many instructions changed
int vka_spv_fminmax(uint32_t *w, size_t nw) {
    if (nw < 5 || w[0] != 0x07230203) return 0;
    uint32_t glsl = 0; int n = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || len > nw - i) return n;
        if (op == OpExtInstImport && len >= 3 && !strncmp((const char *)(w + i + 2), "GLSL.std.450", 4 * (len - 2))) glsl = w[i + 1];
        else if (op == OpExtInst && len >= 5 && glsl && w[i + 3] == glsl && (w[i + 4] == G_NMin || w[i + 4] == G_NMax || w[i + 4] == G_NClamp)) {
            w[i + 4] = w[i + 4] == G_NMin ? G_FMin : w[i + 4] == G_NMax ? G_FMax : G_FClamp; n++;
        }
        i += len;
    }
    return n;
}
