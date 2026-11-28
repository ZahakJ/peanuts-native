// PEANUTS(plus): raw global memory loads of a vertex shader through one pool lookup per base pointer (vka_spvgmem.c). Plain C, no Vulkan
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t calls;    // raw load helper calls in the entry function
    uint32_t groups;   // base pointers looked up once each
    uint32_t sites;    // calls made a range check and a load in the fast body
} vka_gmem_stats;

// The vertex module w (nw words) whose entry function calls the raw global memory load helpers (the GlobalToStorage helper and the run functions of
// vk_android_spv.py cache_raw_loads: (address low, high) → the word(s) there, or 0 in no pool) rewritten as two copies of the entry function: a fast one, where each
// base pointer the calls add an offset to (a pointer the shader loaded) is looked up once in the pool table at set / binding (DMSH_VK_KIND_GMEM_MAP) right after
// it is loaded, and each call becomes a range check against that entry and a load (from the table's sink when out of range), noting a miss; and the original,
// run only when the fast one missed, so every value is the helpers' (mode 1). Mode 2: the fast copy alone, each call out of its entry's range looking each of its
// words up by itself in a branch (the table's search unrolled, no loop), so no second copy holds registers. NULL when the module is not one it rewrites (err says why;
// empty: nothing to do)
uint32_t *vka_spv_gmem_fast(const uint32_t *w, size_t nw, uint32_t set, uint32_t binding, int mode, size_t *out_nw, vka_gmem_stats *st, char *err, size_t errn);
// PEANUTS(plus): every raw global memory load helper of module w rewritten to load at guest address + D, D and the guest block read from the pool table's last entry
// (vka_gdelta.c, DM_VK_GDELTA): no lookup. Stores keep the table. NULL when the module has no load helper (err empty) or cannot be rewritten (err says why)
typedef struct { uint32_t raw, loads, rejected, calls_delta, calls_table; } vka_gdelta_stats;   // raw helpers (any function that reads the table and makes a pointer), load helpers rewritten, load-shaped ones left (their Private words), calls of the rewritten ones and of the others
uint32_t *vka_spv_gdelta(const uint32_t *w, size_t nw, uint32_t set, uint32_t binding, size_t *out_nw, uint32_t *nrew, vka_gdelta_stats *st, char *err, size_t errn);
