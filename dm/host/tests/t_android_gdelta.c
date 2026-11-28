// PEANUTS(plus): DM_VK_GDELTA's helper rewrite (dm/gfx/vk_android/vka_spvgmem.c vka_spv_gdelta) on a module shaped as the translator's (t_android_gdelta.spvasm,
// assembled by the Makefile): the load helper becomes a body without the search loop that reads the table's last entry and loads at guest + delta, its Private words
// 1-3 still stored for main; the store helper and main stay word for word. The output goes to argv[2]; the Makefile runs spirv-val on it when it has one
#include <stdio.h>
#include <stdlib.h>
#include "../../gfx/vk_android/vka_spvgmem.c"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static uint32_t *slurp(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long s = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t *w = malloc((size_t)s); if (w && fread(w, 1, (size_t)s, f) != (size_t)s) { free(w); w = NULL; }
    fclose(f); *n = (size_t)s / 4; return w;
}
static int count(const uint32_t *w, size_t n, uint32_t op, size_t from, size_t to) { int c = 0; for (size_t i = from; i < to && i < n; i += w[i] >> 16) c += (w[i] & 0xffff) == op; return c; }
static size_t fn_at(const uint32_t *w, size_t n, int k) { int c = 0; for (size_t i = 5; i < n; i += w[i] >> 16) if ((w[i] & 0xffff) == OpFunction && c++ == k) return i; return n; }
int main(int argc, char **argv) {
    if (argc < 3) { printf("usage: t_android_gdelta <in.spv> <out.spv>\n"); return 2; }
    size_t n = 0; uint32_t *w = slurp(argv[1], &n);
    CHECK(w && n > 5, "fixture %s not read", argv[1]);
    if (!w) return 1;
    size_t on = 0; uint32_t nr = 0; char er[160];
    CHECK(!vka_spv_gdelta(w, n, 0, 9, &on, &nr, NULL, er, sizeof er) && !er[0], "no table at that binding: nothing, no error");
    vka_gdelta_stats gs; uint32_t *o = vka_spv_gdelta(w, n, 0, 7, &on, &nr, &gs, er, sizeof er);
    CHECK(gs.raw == 3 && gs.loads == 2 && gs.rejected == 0 && gs.calls_delta == 2 && gs.calls_table == 1, "stats: raw %u loads %u rejected %u calls %u delta %u table", gs.raw, gs.loads, gs.rejected, gs.calls_delta, gs.calls_table);
    CHECK(o && nr == 2, "both load helpers rewritten (%u; %s)", nr, er);
    if (o) {
        size_t h = fn_at(o, on, 0), s = fn_at(o, on, 1), m = fn_at(o, on, 3), e = on;
        CHECK(count(o, on, OpLoopMerge, h, s) == 0 && count(w, n, OpLoopMerge, fn_at(w, n, 0), fn_at(w, n, 1)) == 1, "the helper's search loop is gone");
        CHECK(count(o, on, OpConvertUToPtr, h, s) == 4 && count(o, on, OpStore, h, s) == 3, "four word loads, the three Private words stored (%d, %d)", count(o, on, OpConvertUToPtr, h, s), count(o, on, OpStore, h, s));
        CHECK(count(o, on, OpSelect, h, s) == 5, "the in-range selects (%d)", count(o, on, OpSelect, h, s));
        CHECK(fn_at(o, on, 2) - s == fn_at(w, n, 2) - fn_at(w, n, 1) && !memcmp(o + s, w + fn_at(w, n, 1), (fn_at(o, on, 2) - s) * 4), "the store helper word for word");
        CHECK(e - m == n - fn_at(w, n, 3) && !memcmp(o + m, w + fn_at(w, n, 3), (e - m) * 4), "main word for word");
        int names = 0; for (size_t i = 5; i < h; i += o[i] >> 16) if ((o[i] & 0xffff) == OpName) names++;
        CHECK(names == 1, "the old body's names left out, the helper's kept (%d)", names);
        FILE *f = fopen(argv[2], "wb"); if (f) { fwrite(o, 4, on, f); fclose(f); }
        free(o);
    }
    free(w);
    if (!fails) printf("t_android_gdelta: ok\n");
    return fails != 0;
}
