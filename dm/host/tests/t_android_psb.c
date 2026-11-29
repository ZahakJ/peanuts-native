// PEANUTS(plus): DM_VK_PSB_TUNE's rewrite (dm/gfx/vk_android/vka_spvpsb.c vka_spv_psb_tune) on t_android_gdelta's output (the Makefile makes it first): the load
// helper's four word loads at base + 0, 4, 8, 12 become one 4-word vector load (VKA_PSB_VEC), its pointers point into a NonWritable Block (VKA_PSB_RO), both.
// The outputs go to argv[2].vec / .ro / .both; the Makefile runs spirv-val on each when it has one
#include <stdio.h>
#include <stdlib.h>
#include "../../gfx/vk_android/vka_spvpsb.c"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static uint32_t *slurp(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long s = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t *w = malloc((size_t)s); if (w && fread(w, 1, (size_t)s, f) != (size_t)s) { free(w); w = NULL; }
    fclose(f); *n = (size_t)s / 4; return w;
}
static int count(const uint32_t *w, size_t n, uint32_t op) { int c = 0; for (size_t i = 5; i < n; i += w[i] >> 16) c += (w[i] & 0xffff) == op; return c; }
static int count_dec(const uint32_t *w, size_t n, uint32_t op, uint32_t dec, int at) { int c = 0; for (size_t i = 5; i < n; i += w[i] >> 16) c += (w[i] & 0xffff) == op && w[i + at] == dec; return c; }
static void save(const char *base, const char *ext, const uint32_t *o, size_t on) { char p[1024]; snprintf(p, sizeof p, "%s.%s", base, ext); FILE *f = fopen(p, "wb"); if (f) { fwrite(o, 4, on, f); fclose(f); } }
int main(int argc, char **argv) {
    if (argc < 3) { printf("usage: t_android_psb <gdelta out.spv> <out base>\n"); return 2; }
    size_t n = 0; uint32_t *w = slurp(argv[1], &n);
    CHECK(w && n > 5, "fixture %s not read", argv[1]);
    if (!w) return 1;
    int cu = count(w, n, OpConvertUToPtr), lw = count(w, n, OpLoad);
    size_t on = 0; uint32_t nv = 0, nr = 0;
    CHECK(!vka_spv_psb_tune(w, n, 0, &on, &nv, &nr), "no flags: nothing");
    uint32_t *o = vka_spv_psb_tune(w, n, VKA_PSB_VEC, &on, &nv, &nr);
    CHECK(o && nv == 2 && nr == 0, "VEC: both helpers' runs (%u, %u)", nv, nr);
    if (o) {
        CHECK(count(o, on, OpConvertUToPtr) == cu - 4, "VEC: one pointer a run (%d of %d)", count(o, on, OpConvertUToPtr), cu);
        CHECK(count(o, on, OpCompositeExtract) - count(w, n, OpCompositeExtract) == 6 && count(o, on, OpLoad) == lw - 4, "VEC: six words from two vector loads");
        save(argv[2], "vec", o, on); free(o);
    }
    o = vka_spv_psb_tune(w, n, VKA_PSB_RO, &on, &nv, &nr);
    CHECK(o && nv == 0 && nr == 6, "RO: the six load pointers, not the store helper's (%u, %u)", nv, nr);
    if (o) {
        CHECK(count_dec(o, on, OpMemberDecorate, DecNonWritable, 3) == 1 && count_dec(o, on, OpDecorate, DecBlock, 2) == count_dec(w, n, OpDecorate, DecBlock, 2) + 1, "RO: one NonWritable Block (the words' type)");
        CHECK(count(o, on, OpAccessChain) - count(w, n, OpAccessChain) == 6 && count(o, on, OpLoad) == lw, "RO: each pointer through the block's member, the loads as they were");
        save(argv[2], "ro", o, on); free(o);
    }
    o = vka_spv_psb_tune(w, n, VKA_PSB_VEC | VKA_PSB_RO, &on, &nv, &nr);
    CHECK(o && nv == 2 && nr == 2, "both: two runs, their two pointers read-only (%u, %u)", nv, nr);
    if (o) { CHECK(count_dec(o, on, OpMemberDecorate, DecNonWritable, 3) == 2, "both: two blocks (the 4- and 2-word vectors)"); save(argv[2], "both", o, on); free(o); }
    free(w);
    if (!fails) printf("t_android_psb: ok\n");
    return fails != 0;
}
