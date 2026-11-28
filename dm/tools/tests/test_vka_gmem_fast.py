"""vka_spv_gmem_fast (dm/gfx/vk_android/vka_spvgmem.c): a vertex shader's raw global memory loads looked up once per base pointer, in a fast copy of the entry
function, the original run after it only on a miss. A vertex module with a load helper and a two-word run function shaped as the library's (2 int parameters, a
physical pointer, the pool table read; each word looked up by itself, as the library's), a 16-byte helper that returns word 0 and leaves words 1-3 in a Private
array the caller reads (the translator's 128-bit load: one lookup of the address, all four words through that pool's delta), and seven calls at one loaded pointer plus offsets (one of the run function's results stored whole, so kept as a call) is
rewritten, validated by spirv-val, and run before and after by a small SPIR-V interpreter over a pool table of four pools (one with 2 MiB chunk hints, three
found by the search), at base pointers inside each pool, near its end (offsets out of it: the miss path), outside every pool and with offsets: every output the
same, and no read outside the pools and the sink. Built with the host's C compiler; skipped without spirv-as."""
import random
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path
import unittest

REPO = Path(__file__).resolve().parents[3]
SRC = REPO / 'dm/gfx/vk_android/vka_spvgmem.c'
MAIN = r'''
#include "vka_spvgmem.h"
#include <stdio.h>
#include <stdlib.h>
int main(int c, char **v) {
    (void)c; FILE *f = fopen(v[1], "rb"); fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
    uint32_t *w = malloc(n); if (fread(w, 1, n, f) != (size_t)n) return 2; fclose(f);
    size_t on = 0; vka_gmem_stats st; char err[200];
    uint32_t *o = vka_spv_gmem_fast(w, n / 4, 0, 3, atoi(v[3]), &on, &st, err, sizeof err);
    printf("%u %u %u\n", st.calls, st.groups, st.sites);
    if (!o) return 3;
    f = fopen(v[2], "wb"); fwrite(o, 4, on, f); fclose(f); return 0;
}
'''
ASM = r'''
               OpCapability Shader
               OpCapability Int64
               OpCapability PhysicalStorageBufferAddresses
               OpExtension "SPV_KHR_physical_storage_buffer"
               OpMemoryModel PhysicalStorageBuffer64 GLSL450
               OpEntryPoint Vertex %main "main" %o0 %o1 %o2 %o3 %o4 %o5 %o6 %o7 %o8 %o9
               OpDecorate %rarr ArrayStride 4
               OpDecorate %blk BufferBlock
               OpMemberDecorate %blk 0 Offset 0
               OpDecorate %table DescriptorSet 0
               OpDecorate %table Binding 3
               OpDecorate %ssbo DescriptorSet 0
               OpDecorate %ssbo Binding 4
               OpDecorate %o0 Location 0
               OpDecorate %o1 Location 1
               OpDecorate %o2 Location 2
               OpDecorate %o3 Location 3
               OpDecorate %o4 Location 4
               OpDecorate %o5 Location 5
               OpDecorate %o6 Location 6
               OpDecorate %o7 Location 7
               OpDecorate %o8 Location 8
               OpDecorate %o9 Location 9
       %void = OpTypeVoid
         %fv = OpTypeFunction %void
       %uint = OpTypeInt 32 0
        %int = OpTypeInt 32 1
      %ulong = OpTypeInt 64 0
       %bool = OpTypeBool
     %v2uint = OpTypeVector %uint 2
     %v4uint = OpTypeVector %uint 4
       %rarr = OpTypeRuntimeArray %uint
        %blk = OpTypeStruct %rarr
      %p_blk = OpTypePointer Uniform %blk
      %p_u = OpTypePointer Uniform %uint
      %table = OpVariable %p_blk Uniform
       %ssbo = OpVariable %p_blk Uniform
      %p_ou = OpTypePointer Output %uint
     %p_ov4 = OpTypePointer Output %v4uint
         %o0 = OpVariable %p_ou Output
         %o1 = OpVariable %p_ou Output
         %o2 = OpVariable %p_ou Output
         %o3 = OpVariable %p_ou Output
         %o4 = OpVariable %p_ou Output
         %o5 = OpVariable %p_ou Output
         %o6 = OpVariable %p_ov4 Output
         %o7 = OpVariable %p_ou Output
         %o8 = OpVariable %p_ou Output
         %o9 = OpVariable %p_ou Output
     %uint_3 = OpConstant %uint 3
      %arr3 = OpTypeArray %uint %uint_3
     %p_arr = OpTypePointer Private %arr3
      %p_pu = OpTypePointer Private %uint
       %priv = OpVariable %p_arr Private
    %p_psb4 = OpTypePointer PhysicalStorageBuffer %v4uint
      %p_psb = OpTypePointer PhysicalStorageBuffer %uint
       %p_fu = OpTypePointer Function %uint
       %fnii = OpTypeFunction %int %int %int
      %fniv4 = OpTypeFunction %v4uint %int %int
      %int_0 = OpConstant %int 0
      %int_1 = OpConstant %int 1
      %int_2 = OpConstant %int 2
     %int_16 = OpConstant %int 16
     %int_48 = OpConstant %int 48
     %uint_0 = OpConstant %uint 0
     %uint_1 = OpConstant %uint 1
     %uint_2 = OpConstant %uint 2
     %uint_4 = OpConstant %uint 4
     %uint_8 = OpConstant %uint 8
   %uint_64k = OpConstant %uint 64
    %ulong_4 = OpConstant %ulong 4
    %ulong_8 = OpConstant %ulong 8
   %ulong_16 = OpConstant %ulong 16
     %dflt = OpConstant %uint 77
    %v4zero = OpConstantNull %v4uint
       %main = OpFunction %void None %fv
         %m0 = OpLabel
               OpStore %o0 %dflt
               OpStore %o1 %dflt
               OpStore %o2 %dflt
               OpStore %o3 %dflt
               OpStore %o4 %dflt
               OpStore %o5 %dflt
               OpStore %o6 %v4zero
        %ap0 = OpAccessChain %p_u %ssbo %int_0 %int_0
       %plo = OpLoad %uint %ap0
        %ap1 = OpAccessChain %p_u %ssbo %int_0 %int_1
       %phi = OpLoad %uint %ap1
        %ap2 = OpAccessChain %p_u %ssbo %int_0 %int_2
       %idx = OpLoad %uint %ap2
      %iplo = OpBitcast %int %plo
      %iphi = OpBitcast %int %phi
      %iidx = OpBitcast %int %idx
       %off = OpIMul %int %iidx %int_16
        %lo1 = OpIAdd %int %iplo %off
       %ulo1 = OpBitcast %uint %lo1
        %cy1 = OpULessThan %bool %ulo1 %plo
       %cs1 = OpSelect %int %cy1 %int_1 %int_0
       %hi1 = OpIAdd %int %iphi %cs1
        %r1 = OpFunctionCall %int %helper %lo1 %hi1
       %ur1 = OpBitcast %uint %r1
               OpStore %o0 %ur1
        %lo2 = OpIAdd %int %lo1 %int_16
       %ulo2 = OpBitcast %uint %lo2
        %cy2 = OpULessThan %bool %ulo2 %plo
       %cs2 = OpSelect %int %cy2 %int_1 %int_0
       %hi2 = OpIAdd %int %iphi %cs2
        %r2 = OpFunctionCall %int %helper %lo2 %hi2
       %ur2 = OpBitcast %uint %r2
               OpStore %o1 %ur2
        %lo3 = OpIAdd %int %iplo %int_48
        %r3 = OpFunctionCall %int %helper %lo3 %iphi
       %ur3 = OpBitcast %uint %r3
               OpStore %o2 %ur3
        %r4 = OpFunctionCall %int %helper %iplo %iphi
       %ur4 = OpBitcast %uint %r4
               OpStore %o3 %ur4
        %lo5 = OpIAdd %int %off %iplo
        %r5 = OpFunctionCall %v4uint %run %lo5 %iphi
        %e50 = OpCompositeExtract %uint %r5 0
        %e51 = OpCompositeExtract %uint %r5 1
               OpStore %o4 %e50
               OpStore %o5 %e51
        %r6 = OpFunctionCall %v4uint %run %iplo %iphi
               OpStore %o6 %r6
        %lo7 = OpIAdd %int %off %iplo
        %r7 = OpFunctionCall %int %wide %lo7 %iphi
       %ur7 = OpBitcast %uint %r7
               OpStore %o0 %ur7
       %q0 = OpAccessChain %p_pu %priv %int_0
       %q0v = OpLoad %uint %q0
               OpStore %o7 %q0v
       %q1 = OpAccessChain %p_pu %priv %int_1
       %q1v = OpLoad %uint %q1
               OpStore %o8 %q1v
       %q2 = OpAccessChain %p_pu %priv %int_2
       %q2v = OpLoad %uint %q2
               OpStore %o9 %q2v
               OpReturn
               OpFunctionEnd
; the helper: the word at (hi:lo) through the pool whose [start, end) holds it (a linear scan of entries 1..63), else 0
     %helper = OpFunction %int None %fnii
         %hl = OpFunctionParameter %int
         %hh = OpFunctionParameter %int
         %h0 = OpLabel
         %vi = OpVariable %p_fu Function
         %vr = OpVariable %p_fu Function
               OpStore %vi %uint_1
               OpStore %vr %uint_0
        %ul = OpBitcast %uint %hl
        %uh = OpBitcast %uint %hh
        %av = OpCompositeConstruct %v2uint %ul %uh
         %a = OpBitcast %ulong %av
               OpBranch %hh0
        %hh0 = OpLabel
               OpLoopMerge %hm %hc None
               OpBranch %hb
         %hb = OpLabel
          %i = OpLoad %uint %vi
         %i8 = OpIMul %uint %i %uint_8
        %c0 = OpAccessChain %p_u %table %int_0 %i8
        %w0 = OpLoad %uint %c0
        %i81 = OpIAdd %uint %i8 %uint_1
        %c1 = OpAccessChain %p_u %table %int_0 %i81
        %w1 = OpLoad %uint %c1
        %i82 = OpIAdd %uint %i8 %uint_2
        %c2 = OpAccessChain %p_u %table %int_0 %i82
        %w2 = OpLoad %uint %c2
        %i83 = OpIAdd %uint %i82 %uint_1
        %c3 = OpAccessChain %p_u %table %int_0 %i83
        %w3 = OpLoad %uint %c3
        %i84 = OpIAdd %uint %i8 %uint_4
        %c4 = OpAccessChain %p_u %table %int_0 %i84
        %w4 = OpLoad %uint %c4
        %i85 = OpIAdd %uint %i84 %uint_1
        %c5 = OpAccessChain %p_u %table %int_0 %i85
        %w5 = OpLoad %uint %c5
        %sv = OpCompositeConstruct %v2uint %w0 %w1
         %s = OpBitcast %ulong %sv
        %ev = OpCompositeConstruct %v2uint %w2 %w3
         %e = OpBitcast %ulong %ev
        %dv = OpCompositeConstruct %v2uint %w4 %w5
         %d = OpBitcast %ulong %dv
        %g1 = OpULessThanEqual %bool %s %a
        %a4 = OpIAdd %ulong %a %ulong_4
        %g2 = OpULessThanEqual %bool %a4 %e
        %gg = OpLogicalAnd %bool %g1 %g2
               OpSelectionMerge %hj None
               OpBranchConditional %gg %hy %hj
         %hy = OpLabel
         %pa = OpIAdd %ulong %a %d
         %pp = OpConvertUToPtr %p_psb %pa
         %pw = OpLoad %uint %pp Aligned 4
               OpStore %vr %pw
               OpBranch %hj
         %hj = OpLabel
         %i1 = OpIAdd %uint %i %uint_1
               OpStore %vi %i1
               OpBranch %hc
         %hc = OpLabel
         %i2 = OpLoad %uint %vi
         %lt = OpULessThan %bool %i2 %uint_64k
               OpBranchConditional %lt %hh0 %hm
         %hm = OpLabel
         %rv = OpLoad %uint %vr
         %ri = OpBitcast %int %rv
               OpReturnValue %ri
               OpFunctionEnd
; a run function: two words, the rest 0
     %run = OpFunction %v4uint None %fniv4
         %Rhl = OpFunctionParameter %int
         %Rhh = OpFunctionParameter %int
         %Rh0 = OpLabel
         %Rvi = OpVariable %p_fu Function
         %Rvr = OpVariable %p_fu Function
        %Rvr2 = OpVariable %p_fu Function
               OpStore %Rvi %uint_1
               OpStore %Rvr %uint_0
               OpStore %Rvr2 %uint_0
        %Rul = OpBitcast %uint %Rhl
        %Ruh = OpBitcast %uint %Rhh
        %Rav = OpCompositeConstruct %v2uint %Rul %Ruh
         %Ra = OpBitcast %ulong %Rav
               OpBranch %Rhh0
        %Rhh0 = OpLabel
               OpLoopMerge %Rhm %Rhc None
               OpBranch %Rhb
         %Rhb = OpLabel
          %Ri = OpLoad %uint %Rvi
         %Ri8 = OpIMul %uint %Ri %uint_8
        %Rc0 = OpAccessChain %p_u %table %int_0 %Ri8
        %Rw0 = OpLoad %uint %Rc0
        %Ri81 = OpIAdd %uint %Ri8 %uint_1
        %Rc1 = OpAccessChain %p_u %table %int_0 %Ri81
        %Rw1 = OpLoad %uint %Rc1
        %Ri82 = OpIAdd %uint %Ri8 %uint_2
        %Rc2 = OpAccessChain %p_u %table %int_0 %Ri82
        %Rw2 = OpLoad %uint %Rc2
        %Ri83 = OpIAdd %uint %Ri82 %uint_1
        %Rc3 = OpAccessChain %p_u %table %int_0 %Ri83
        %Rw3 = OpLoad %uint %Rc3
        %Ri84 = OpIAdd %uint %Ri8 %uint_4
        %Rc4 = OpAccessChain %p_u %table %int_0 %Ri84
        %Rw4 = OpLoad %uint %Rc4
        %Ri85 = OpIAdd %uint %Ri84 %uint_1
        %Rc5 = OpAccessChain %p_u %table %int_0 %Ri85
        %Rw5 = OpLoad %uint %Rc5
        %Rsv = OpCompositeConstruct %v2uint %Rw0 %Rw1
         %Rs = OpBitcast %ulong %Rsv
        %Rev = OpCompositeConstruct %v2uint %Rw2 %Rw3
         %Re = OpBitcast %ulong %Rev
        %Rdv = OpCompositeConstruct %v2uint %Rw4 %Rw5
         %Rd = OpBitcast %ulong %Rdv
        %Rg1 = OpULessThanEqual %bool %Rs %Ra
        %Ra4 = OpIAdd %ulong %Ra %ulong_4
        %Rg2 = OpULessThanEqual %bool %Ra4 %Re
        %Rgg = OpLogicalAnd %bool %Rg1 %Rg2
               OpSelectionMerge %Rhj None
               OpBranchConditional %Rgg %Rhy %Rhj
         %Rhy = OpLabel
         %Rpa = OpIAdd %ulong %Ra %Rd
         %Rpp = OpConvertUToPtr %p_psb %Rpa
         %Rpw = OpLoad %uint %Rpp Aligned 4
               OpStore %Rvr %Rpw
               OpBranch %Rhj
         %Rhj = OpLabel
        %Rb1 = OpIAdd %ulong %Ra %ulong_4
        %Rb2 = OpIAdd %ulong %Ra %ulong_8
        %Rq1 = OpULessThanEqual %bool %Rs %Rb1
        %Rq2 = OpULessThanEqual %bool %Rb2 %Re
        %Rqq = OpLogicalAnd %bool %Rq1 %Rq2
               OpSelectionMerge %Rhk None
               OpBranchConditional %Rqq %Rhz %Rhk
        %Rhz = OpLabel
        %Rpa2 = OpIAdd %ulong %Rb1 %Rd
        %Rpp2 = OpConvertUToPtr %p_psb %Rpa2
        %Rpw2 = OpLoad %uint %Rpp2 Aligned 4
               OpStore %Rvr2 %Rpw2
               OpBranch %Rhk
        %Rhk = OpLabel
         %Ri1 = OpIAdd %uint %Ri %uint_1
               OpStore %Rvi %Ri1
               OpBranch %Rhc
         %Rhc = OpLabel
         %Ri2 = OpLoad %uint %Rvi
         %Rlt = OpULessThan %bool %Ri2 %uint_64k
               OpBranchConditional %Rlt %Rhh0 %Rhm
         %Rhm = OpLabel
         %Rrv = OpLoad %uint %Rvr
        %Rrv2 = OpLoad %uint %Rvr2
        %Rri = OpCompositeConstruct %v4uint %Rrv %Rrv2 %uint_0 %uint_0
               OpReturnValue %Rri
               OpFunctionEnd
; a 16-byte load: word 0 returned, words 1-3 left in the Private array (0 in no pool), as the translator's 128-bit helper
     %wide = OpFunction %int None %fnii
         %Whl = OpFunctionParameter %int
         %Whh = OpFunctionParameter %int
         %Wh0 = OpLabel
         %Wvi = OpVariable %p_fu Function
         %Wvr = OpVariable %p_fu Function
               OpStore %Wvi %uint_1
               OpStore %Wvr %uint_0
        %Wz0 = OpAccessChain %p_pu %priv %int_0
               OpStore %Wz0 %uint_0
        %Wz1 = OpAccessChain %p_pu %priv %int_1
               OpStore %Wz1 %uint_0
        %Wz2 = OpAccessChain %p_pu %priv %int_2
               OpStore %Wz2 %uint_0
        %Wul = OpBitcast %uint %Whl
        %Wuh = OpBitcast %uint %Whh
        %Wav = OpCompositeConstruct %v2uint %Wul %Wuh
         %Wa = OpBitcast %ulong %Wav
               OpBranch %Whh0
        %Whh0 = OpLabel
               OpLoopMerge %Whm %Whc None
               OpBranch %Whb
         %Whb = OpLabel
          %Wi = OpLoad %uint %Wvi
         %Wi8 = OpIMul %uint %Wi %uint_8
        %Wc0 = OpAccessChain %p_u %table %int_0 %Wi8
        %Ww0 = OpLoad %uint %Wc0
        %Wi81 = OpIAdd %uint %Wi8 %uint_1
        %Wc1 = OpAccessChain %p_u %table %int_0 %Wi81
        %Ww1 = OpLoad %uint %Wc1
        %Wi82 = OpIAdd %uint %Wi8 %uint_2
        %Wc2 = OpAccessChain %p_u %table %int_0 %Wi82
        %Ww2 = OpLoad %uint %Wc2
        %Wi83 = OpIAdd %uint %Wi82 %uint_1
        %Wc3 = OpAccessChain %p_u %table %int_0 %Wi83
        %Ww3 = OpLoad %uint %Wc3
        %Wi84 = OpIAdd %uint %Wi8 %uint_4
        %Wc4 = OpAccessChain %p_u %table %int_0 %Wi84
        %Ww4 = OpLoad %uint %Wc4
        %Wi85 = OpIAdd %uint %Wi84 %uint_1
        %Wc5 = OpAccessChain %p_u %table %int_0 %Wi85
        %Ww5 = OpLoad %uint %Wc5
        %Wsv = OpCompositeConstruct %v2uint %Ww0 %Ww1
         %Ws = OpBitcast %ulong %Wsv
        %Wev = OpCompositeConstruct %v2uint %Ww2 %Ww3
         %We = OpBitcast %ulong %Wev
        %Wdv = OpCompositeConstruct %v2uint %Ww4 %Ww5
         %Wd = OpBitcast %ulong %Wdv
        %Wg1 = OpULessThanEqual %bool %Ws %Wa
        %Wa4 = OpIAdd %ulong %Wa %ulong_4
        %Wg2 = OpULessThanEqual %bool %Wa4 %We
        %Wgg = OpLogicalAnd %bool %Wg1 %Wg2
               OpSelectionMerge %Whj None
               OpBranchConditional %Wgg %Why %Whj
         %Why = OpLabel
         %Wpa = OpIAdd %ulong %Wa %Wd
        %Wpp = OpConvertUToPtr %p_psb4 %Wpa
        %Wpv = OpLoad %v4uint %Wpp Aligned 4
        %Wpw = OpCompositeExtract %uint %Wpv 0
        %Wx1 = OpCompositeExtract %uint %Wpv 1
        %Wy0 = OpAccessChain %p_pu %priv %int_0
               OpStore %Wy0 %Wx1
        %Wx2 = OpCompositeExtract %uint %Wpv 2
        %Wy1 = OpAccessChain %p_pu %priv %int_1
               OpStore %Wy1 %Wx2
        %Wx3 = OpCompositeExtract %uint %Wpv 3
        %Wy2 = OpAccessChain %p_pu %priv %int_2
               OpStore %Wy2 %Wx3
               OpStore %Wvr %Wpw
               OpBranch %Whj
         %Whj = OpLabel
         %Wi1 = OpIAdd %uint %Wi %uint_1
               OpStore %Wvi %Wi1
               OpBranch %Whc
         %Whc = OpLabel
         %Wi2 = OpLoad %uint %Wvi
         %Wlt = OpULessThan %bool %Wi2 %uint_64k
               OpBranchConditional %Wlt %Whh0 %Whm
         %Whm = OpLabel
         %Wrv = OpLoad %uint %Wvr
         %Wri = OpBitcast %int %Wrv
               OpReturnValue %Wri
               OpFunctionEnd
'''

# A small SPIR-V interpreter: the instructions these modules use; integers as unsigned bit patterns, a read outside the pools and the sink an error
def words(p):
    b = open(p, 'rb').read(); return list(struct.unpack('<%dI' % (len(b) // 4), b))
class Mod:
    def __init__(s, w):
        s.ins = []; i = 5
        while i < len(w):
            n = w[i] >> 16; s.ins.append(w[i:i + n]); i += n
        s.types, s.consts, s.vars, s.funcs, s.deco = {}, {}, {}, {}, {}
        cur = None
        for k, x in enumerate(s.ins):
            op = x[0] & 0xffff
            if op == 71 and len(x) >= 4: s.deco.setdefault(x[1], {})[x[2]] = x[3]
            if op in (21, 22): s.types[x[1]] = ('int', x[2]) if op == 21 else ('float', x[2])
            elif op == 20: s.types[x[1]] = ('bool',)
            elif op == 23: s.types[x[1]] = ('vec', x[2], x[3])
            elif op == 32: s.types[x[1]] = ('ptr', x[2], x[3])
            elif op == 19: s.types[x[1]] = ('void',)
            elif op == 43:
                wd = s.types[x[1]][1]; s.consts[x[2]] = x[3] if wd == 32 else x[3] | x[4] << 32
            elif op == 41: s.consts[x[2]] = True
            elif op == 42: s.consts[x[2]] = False
            elif op == 46:
                t = s.types[x[1]]; s.consts[x[2]] = tuple([0] * t[2]) if t[0] == 'vec' else (False if t[0] == 'bool' else 0)
            elif op == 59 and cur is None: s.vars[x[2]] = x
            elif op == 54: cur = x[2]; s.funcs[cur] = [k, None]
            elif op == 56: s.funcs[cur][1] = k; cur = None
        for k, x in enumerate(s.ins):
            if x[0] & 0xffff == 15: s.entry = x[2]
def width(m, t):
    tt = m.types[t]; return tt[1] if tt[0] == 'int' else 32
def run(m, env):
    mem = {}   # global variable cells
    for vid, x in m.vars.items():
        sc = x[3]
        if sc in (3, 6): mem[vid] = m.consts.get(x[4]) if len(x) > 4 else 0
    def base_sc(v): return m.vars[v][3] if v in m.vars else None
    def load(p):
        k = p[0]
        if k == 'elt': d = mem.setdefault(p[1], {}); return d.get(p[2], 0) if isinstance(d, dict) else 0
        if k == 'var': return p[1][p[2]]
        if k == 'buf': return env[p[1]][p[2]]
        if k == 'phys':
            a = p[1]
            if a in env['phys']: return env['phys'][a]
            if env['sink'] <= a < env['sink'] + 8192: return 0x5151
            raise RuntimeError('wild read %#x' % a)
    def store(p, v):
        if p[0] == 'elt':
            d = mem.get(p[1]); d = d if isinstance(d, dict) else {}; d[p[2]] = v; mem[p[1]] = d
        elif p[0] == 'var': p[1][p[2]] = v
        else: raise RuntimeError('store to %s' % p[0])
    def call(fid, args):
        a, e = m.funcs[fid]; body = m.ins[a:e + 1]
        val, local = {}, {}
        params = [x[2] for x in body if x[0] & 0xffff == 55]
        for p, v in zip(params, args): val[p] = v
        labels = {x[1]: i for i, x in enumerate(body) if x[0] & 0xffff == 248}
        def V(i): return val[i] if i in val else m.consts[i] if i in m.consts else ('var', mem, i) if i in m.vars else None
        k = 1; prev = blk = None; steps = 0
        while True:
            steps += 1
            if steps > 10 ** 6: raise RuntimeError('too long')
            x = body[k]; op = x[0] & 0xffff; k += 1
            if op == 248: prev, blk = blk, x[1]; continue
            if op in (55, 247, 246, 8, 317): continue
            if op == 245: val[x[2]] = next(V(v) for v, p in zip(x[3::2], x[4::2]) if p == prev); continue
            if op == 59: local[x[2]] = m.consts.get(x[4]) if len(x) > 4 else 0; val[x[2]] = ('var', local, x[2]); continue
            if op == 249: k = labels[x[1]] + 0; continue
            if op == 250: k = labels[x[2] if V(x[1]) else x[3]]; continue
            if op == 253: return None
            if op == 254: return V(x[1])
            if op == 62: store(V(x[1]), V(x[2])); continue
            r, t = x[2], x[1]
            W = lambda: width(m, t)
            M = lambda v: v & ((1 << W()) - 1)
            if op == 61:
                pt, tt = V(x[3]), m.types[t]
                val[r] = tuple(load(('phys', pt[1] + 4 * k)) for k in range(tt[2])) if pt[0] == 'phys' and tt[0] == 'vec' else load(pt)
            elif op == 65 and base_sc(x[3]) == 6:   # an element of a Private array
                val[r] = ('elt', x[3], V(x[4]))
            elif op == 65:
                base = x[3]; idx = [V(i) for i in x[4:]]
                name = 'table' if m.deco.get(base, {}).get(33) == env['tbind'] else 'ssbo'
                val[r] = ('buf', name, idx[1])
            elif op == 57: val[r] = call(x[3], [V(i) for i in x[4:]])
            elif op == 80: val[r] = tuple(V(i) for i in x[3:])
            elif op == 81: val[r] = V(x[3])[x[4]]
            elif op == 124:
                v = V(x[3]); tt = m.types[t]
                if isinstance(v, tuple): val[r] = v[0] | v[1] << 32
                elif tt[0] == 'vec': val[r] = (v & 0xffffffff, v >> 32)
                else: val[r] = v
            elif op == 83: val[r] = V(x[3])
            elif op == 128: val[r] = M(V(x[3]) + V(x[4]))
            elif op == 132: val[r] = M(V(x[3]) * V(x[4]))
            elif op == 194: val[r] = V(x[3]) >> V(x[4])
            elif op == 196: val[r] = M(V(x[3]) << V(x[4]))
            elif op == 197: val[r] = V(x[3]) | V(x[4])
            elif op == 199: val[r] = V(x[3]) & V(x[4])
            elif op == 176: val[r] = V(x[3]) < V(x[4])
            elif op == 178: val[r] = V(x[3]) <= V(x[4])
            elif op == 174: val[r] = V(x[3]) >= V(x[4])
            elif op == 170: val[r] = V(x[3]) == V(x[4])
            elif op == 171: val[r] = V(x[3]) != V(x[4])
            elif op == 167: val[r] = V(x[3]) and V(x[4])
            elif op == 166: val[r] = V(x[3]) or V(x[4])
            elif op == 168: val[r] = not V(x[3])
            elif op == 169: val[r] = V(x[4]) if V(x[3]) else V(x[5])
            elif op == 120: val[r] = ('phys', V(x[3]))
            else: raise RuntimeError('op %d' % op)
    call(m.entry, [])
    env["priv"] = {k: v for k, v in mem.items() if m.vars[k][3] == 6}
    return {k: v for k, v in mem.items() if m.vars[k][3] == 3}


def mk(pools):
    table = [0xffffffff] * (8192 * 8); table[0:8] = [0] * 8
    sink = 0x7000002000; table[6], table[7] = sink & 0xffffffff, sink >> 32
    phys = {}
    for e, (st, sz, d) in enumerate(pools, 1):
        en = st + sz
        table[e * 8:e * 8 + 6] = [st & 0xffffffff, st >> 32, en & 0xffffffff, en >> 32, d & 0xffffffff, (d >> 32) & 0xffffffff]
        table[e * 8 + 6] = 0; table[e * 8 + 7] = 0
        for off in list(range(0, min(sz, 4096), 4)) + list(range(max(0, sz - 4096), sz, 4)): phys[(st + d + off) & (2 ** 64 - 1)] = (st + off) * 2654435761 & 0xffffffff
        c0, c1 = (st + (1 << 21) - 1) >> 21, en >> 21   # chunks wholly in the pool get a hint
        for c in range(c0, min(c1, c0 + 64)): table[(c & 8191) * 8 + 6] = (c << 13) | e
    return table, sink, phys


class GmemFast(unittest.TestCase):
    def test_same_outputs(self):
        for mode in (1, 2):
            with self.subTest(mode=mode): self.same_outputs(mode)

    def same_outputs(self, mode):
        cc, asm = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang'), shutil.which('spirv-as')
        if not cc or not asm: self.skipTest('no C compiler or spirv-as')
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); (d / 'm.c').write_text(MAIN); (d / 'vs.spvasm').write_text(ASM)
            subprocess.run([cc, '-O1', '-I', str(SRC.parent), '-o', str(d / 'run'), str(d / 'm.c'), str(SRC)], check=True)
            subprocess.run([asm, '--target-env', 'vulkan1.0', str(d / 'vs.spvasm'), '-o', str(d / 'vs.spv')], check=True)
            r = subprocess.run([str(d / 'run'), str(d / 'vs.spv'), str(d / 'out.spv'), str(mode)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout)
            self.assertEqual(r.stdout.split(), ['7', '1', '6'])
            val = shutil.which('spirv-val')
            if val: subprocess.run([val, '--target-env', 'vulkan1.0', str(d / 'out.spv')], check=True)
            A, B = Mod(words(d / 'vs.spv')), Mod(words(d / 'out.spv'))
        pools = [(0x4100001000, 0x2000, 0x1000000000), (0x4100003000, 0x1000, 0x2000000000), (0x4200000000, 8 << 20, 0x0800000000), (0x4300000040, 0x800, 0x100)]
        table, sink, phys = mk(pools)
        cases = [(p, idx) for st, sz, _ in pools for p in (st, st + 0x40, st + sz - 0x40, st + sz - 4, st + sz - 0x100) for idx in (0, 1, 2, 3, 5, 200)]
        cases += [(0x4500000000, 0), (0x4100000ff0, 0), (0x42007ffff0, 1)]
        missed = 0
        for p, idx in cases:
            env = {'table': table, 'ssbo': [p & 0xffffffff, p >> 32, idx] + [0] * 5, 'phys': phys, 'sink': sink, 'tbind': 3}
            try: ra = run(A, env)
            except RuntimeError: continue   # the original reads outside every pool (a 16-byte load at a pool's last word): no reference
            envb = dict(env)
            rb = run(B, envb)
            self.assertEqual(ra, rb, (hex(p), idx))
            missed += any(v is True for v in envb['priv'].values())
        if mode == 1: self.assertTrue(0 < missed < len(cases), missed)   # both paths taken


if __name__ == '__main__':
    unittest.main()
