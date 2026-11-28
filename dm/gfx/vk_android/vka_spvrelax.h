// PEANUTS(plus): reduced precision for pixel shaders (vka_spvrelax.c). Plain C, no Vulkan
#pragma once
#include <stddef.h>
#include <stdint.h>

// What vka_spv_relax did to one module
typedef struct {
    uint32_t arith;    // float arithmetic results decorated RelaxedPrecision
    uint32_t samples;  // texture sample results decorated (16-bit texel returns)
    uint32_t highp;    // float values kept at 32 bits because they reach a coordinate, a comparison, a conversion to bits or a precise depth
    uint32_t floats;   // float arithmetic results in the module (the share is arith / floats)
} vka_relax_stats;

// The pixel module w (nw words) with RelaxedPrecision on float arithmetic, so the driver may run it at 16 bits (Turnip: spirv_to_nir's mediump_16bit_alu, then
// half registers; Qualcomm's driver: mediump). mode 1: only values computed from texels of multi-channel colour samples and from the guest's own half-float
// unpacks (HADD2 / HFMA2 operands), with constants and uniform loads; mode 2: every float result but those that reach a texture coordinate, a comparison,
// a conversion to integer or bits, a derivative or a precise (NoContraction) result. In both modes those last values stay 32-bit. A malloc'd copy (*out_nw
// words), NULL when there is nothing to decorate (err empty) or the module is not one it reads (err says why)
uint32_t *vka_spv_relax(const uint32_t *w, size_t nw, int mode, size_t *out_nw, vka_relax_stats *st, char *err, size_t errn);
// GLSL.std.450 NMin / NMax / NClamp made FMin / FMax / FClamp in module w, in place; → how many (vka_spvrelax.c)
int vka_spv_fminmax(uint32_t *w, size_t nw);
