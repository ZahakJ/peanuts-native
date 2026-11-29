// PEANUTS(plus): vka_spvpsb.c (loads through physical pointers: one vector load a run of words, read-only blocks)
#pragma once
#include <stddef.h>
#include <stdint.h>
enum { VKA_PSB_VEC = 1, VKA_PSB_RO = 2 };
// The module with its physical-pointer loads rewritten as flags asks (malloc'd, *out_nw words; *nvec runs of words made one vector load, *nro pointers made
// read-only blocks), or NULL when nothing changes
uint32_t *vka_spv_psb_tune(const uint32_t *w, size_t nw, int flags, size_t *out_nw, uint32_t *nvec, uint32_t *nro);
