// PEANUTS(plus): reduced precision in pixel shaders (dm/gfx/vk_android/vka_spvrelax.c), on the host: a small fragment shader (assembled with spirv-as, valid for
// Vulkan 1.0) whose results are named, checked by which of them each mode decorates RelaxedPrecision, and by spirv-val when it is on the PATH. DM_VK_SPV_DIR=<folder of
// .spv pixel modules> also runs both modes on each of those, validates them and prints the share of float results relaxed
//   tint, lit   colour math from a texel of a sample read in three channels: modes 1 and 2
//   world, mixed  math on a varying (a world position): mode 2 only
//   warp        texel math that feeds a texture coordinate: never;  dz: FragDepth: never
//   screen      texel math of a sample at a coordinate computed from FragCoord (a screen-space target): mode 2 only
//   half, again  a half-float unpack, moved through an integer register variable by bit casts: modes 1 and 2
// vka_spv_fminmax (NMin / NMax / NClamp as F forms) runs on the folder's modules too
#include "../../gfx/vk_android/vka_spvrelax.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const uint32_t FS[433] = {
    0x07230203, 0x00010000, 0x00070000, 0x00000047, 0x00000000, 0x00020011, 0x00000001, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e,
    0x00000000, 0x0003000e, 0x00000000, 0x00000001, 0x000a000f, 0x00000004, 0x00000002, 0x6e69616d, 0x00000000, 0x00000003, 0x00000004, 0x00000005,
    0x00000006, 0x00000007, 0x00030010, 0x00000002, 0x00000007, 0x00030010, 0x00000002, 0x0000000c, 0x00040005, 0x00000008, 0x746e6974, 0x00000000,
    0x00030005, 0x00000009, 0x0074696c, 0x00040005, 0x0000000a, 0x6c726f77, 0x00000064, 0x00040005, 0x0000000b, 0x6578696d, 0x00000064, 0x00040005,
    0x0000000c, 0x70726177, 0x00000000, 0x00030005, 0x0000000d, 0x00007a64, 0x00030005, 0x0000000e, 0x00000063, 0x00030005, 0x0000000f, 0x00000064,
    0x00040005, 0x00000010, 0x666c6168, 0x00000000, 0x00030005, 0x00000011, 0x00676572, 0x00040005, 0x00000012, 0x69616761, 0x0000006e, 0x00040005,
    0x00000013, 0x65726373, 0x00006e65, 0x00040047, 0x00000014, 0x00000022, 0x00000000, 0x00040047, 0x00000014, 0x00000021, 0x00000000, 0x00040047,
    0x00000003, 0x0000001e, 0x00000000, 0x00040047, 0x00000004, 0x0000001e, 0x00000001, 0x00040047, 0x00000005, 0x0000001e, 0x00000000, 0x00040047,
    0x00000006, 0x0000000b, 0x00000016, 0x00040047, 0x00000007, 0x0000000b, 0x0000000f, 0x00020013, 0x00000015, 0x00030021, 0x00000016, 0x00000015,
    0x00030016, 0x00000017, 0x00000020, 0x00040015, 0x00000018, 0x00000020, 0x00000000, 0x00040017, 0x00000019, 0x00000017, 0x00000002, 0x00040017,
    0x0000001a, 0x00000017, 0x00000003, 0x00040017, 0x0000001b, 0x00000017, 0x00000004, 0x00020014, 0x0000001c, 0x00090019, 0x0000001d, 0x00000017,
    0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x0000001e, 0x0000001d, 0x00040020, 0x0000001f, 0x00000000,
    0x0000001e, 0x0004003b, 0x0000001f, 0x00000014, 0x00000000, 0x00040020, 0x00000020, 0x00000001, 0x00000019, 0x00040020, 0x00000021, 0x00000001,
    0x0000001a, 0x00040020, 0x00000022, 0x00000003, 0x0000001b, 0x00040020, 0x00000023, 0x00000001, 0x0000001b, 0x00040020, 0x00000024, 0x00000003,
    0x00000017, 0x00040020, 0x00000025, 0x00000007, 0x00000018, 0x0004003b, 0x00000020, 0x00000003, 0x00000001, 0x0004003b, 0x00000021, 0x00000004,
    0x00000001, 0x0004003b, 0x00000022, 0x00000005, 0x00000003, 0x0004003b, 0x00000024, 0x00000006, 0x00000003, 0x0004003b, 0x00000023, 0x00000007,
    0x00000001, 0x0004002b, 0x00000017, 0x00000026, 0x3f000000, 0x0004002b, 0x00000017, 0x00000027, 0x3e800000, 0x0004002b, 0x00000017, 0x00000028,
    0x40000000, 0x0004002b, 0x00000017, 0x00000029, 0x3c23d70a, 0x0006002c, 0x0000001a, 0x0000002a, 0x00000026, 0x00000026, 0x00000026, 0x0006002c,
    0x0000001a, 0x0000002b, 0x00000027, 0x00000027, 0x00000027, 0x0004002b, 0x00000018, 0x0000002c, 0x3c003800, 0x00050036, 0x00000015, 0x00000002,
    0x00000000, 0x00000016, 0x000200f8, 0x0000002d, 0x0004003b, 0x00000025, 0x00000011, 0x00000007, 0x0004003d, 0x0000001e, 0x0000002e, 0x00000014,
    0x0004003d, 0x00000019, 0x0000002f, 0x00000003, 0x00050057, 0x0000001b, 0x0000000e, 0x0000002e, 0x0000002f, 0x00050057, 0x0000001b, 0x0000000f,
    0x0000002e, 0x0000002f, 0x00050051, 0x00000017, 0x00000030, 0x0000000f, 0x00000000, 0x0008004f, 0x0000001a, 0x00000031, 0x0000000e, 0x0000000e,
    0x00000000, 0x00000001, 0x00000002, 0x00050085, 0x0000001a, 0x00000008, 0x00000031, 0x0000002a, 0x00050081, 0x0000001a, 0x00000009, 0x00000008,
    0x0000002b, 0x0004003d, 0x0000001a, 0x00000032, 0x00000004, 0x0005008e, 0x0000001a, 0x0000000a, 0x00000032, 0x00000028, 0x00050081, 0x0000001a,
    0x0000000b, 0x00000009, 0x0000000a, 0x0007004f, 0x00000019, 0x00000033, 0x0000000e, 0x0000000e, 0x00000000, 0x00000001, 0x0005008e, 0x00000019,
    0x0000000c, 0x00000033, 0x00000029, 0x00050081, 0x00000019, 0x00000034, 0x0000002f, 0x0000000c, 0x00050057, 0x0000001b, 0x00000035, 0x0000002e,
    0x00000034, 0x00050051, 0x00000017, 0x00000036, 0x00000035, 0x00000003, 0x000500b8, 0x0000001c, 0x00000037, 0x00000036, 0x00000026, 0x00050051,
    0x00000017, 0x00000038, 0x00000032, 0x00000002, 0x00050085, 0x00000017, 0x0000000d, 0x00000038, 0x00000026, 0x0003003e, 0x00000006, 0x0000000d,
    0x0006000c, 0x00000019, 0x00000039, 0x00000001, 0x0000003e, 0x0000002c, 0x00050051, 0x00000017, 0x0000003a, 0x00000039, 0x00000000, 0x00050085,
    0x00000017, 0x00000010, 0x0000003a, 0x00000028, 0x0004007c, 0x00000018, 0x0000003b, 0x00000010, 0x0003003e, 0x00000011, 0x0000003b, 0x0004003d,
    0x00000018, 0x0000003c, 0x00000011, 0x0004007c, 0x00000017, 0x0000003d, 0x0000003c, 0x00050081, 0x00000017, 0x00000012, 0x0000003d, 0x00000027,
    0x0004003d, 0x0000001b, 0x0000003e, 0x00000007, 0x0007004f, 0x00000019, 0x0000003f, 0x0000003e, 0x0000003e, 0x00000000, 0x00000001, 0x0005008e,
    0x00000019, 0x00000040, 0x0000003f, 0x00000029, 0x00050057, 0x0000001b, 0x00000041, 0x0000002e, 0x00000040, 0x0008004f, 0x0000001a, 0x00000042,
    0x00000041, 0x00000041, 0x00000000, 0x00000001, 0x00000002, 0x00050085, 0x0000001a, 0x00000013, 0x00000042, 0x0000002a, 0x00050081, 0x0000001a,
    0x00000043, 0x0000000b, 0x00000013, 0x00050050, 0x0000001b, 0x00000044, 0x00000043, 0x00000030, 0x0003003e, 0x00000005, 0x00000044, 0x000300f7,
    0x00000045, 0x00000000, 0x000400fa, 0x00000037, 0x00000046, 0x00000045, 0x000200f8, 0x00000046, 0x000100fc, 0x000200f8, 0x00000045, 0x000100fd,
    0x00010038,
};
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static int have_val(void) { return system("spirv-val --version >/dev/null 2>&1") == 0; }
static int validate(const uint32_t *w, size_t n, const char *tag) {
    char path[256]; snprintf(path, sizeof path, "/tmp/t_spvrelax_%d.spv", (int)getpid());
    FILE *f = fopen(path, "wb"); if (!f) return 0; fwrite(w, 4, n, f); fclose(f);
    char cmd[400]; snprintf(cmd, sizeof cmd, "spirv-val --target-env vulkan1.3 %s", path);
    int r = system(cmd); unlink(path);
    if (r) printf("  spirv-val failed on %s\n", tag);
    return r == 0;
}
static uint32_t id_named(const uint32_t *w, size_t n, const char *name) {
    for (size_t i = 5; i < n; i += w[i] >> 16) if ((w[i] & 0xffff) == 5 && !strcmp((const char *)(w + i + 2), name)) return w[i + 1];
    return 0;
}
static int relaxed(const uint32_t *w, size_t n, uint32_t id) {
    for (size_t i = 5; i < n; i += w[i] >> 16) if ((w[i] & 0xffff) == 71 && (w[i] >> 16) == 3 && w[i + 1] == id && w[i + 2] == 0) return 1;
    return 0;
}
int main(void) {
    int val = have_val();
    size_t nw = sizeof FS / sizeof *FS;
    static const struct { const char *name; int m1, m2; } want[] = {{"tint", 1, 1}, {"lit", 1, 1}, {"world", 0, 1}, {"mixed", 0, 1}, {"warp", 0, 0}, {"dz", 0, 0},
                                                                   {"half", 1, 1}, {"again", 1, 1}, {"c", 0, 0}, {"d", 0, 0}, {"screen", 0, 1}};
    for (int mode = 1; mode <= 2; mode++) {
        size_t on = 0; vka_relax_stats st; char err[160];
        uint32_t *o = vka_spv_relax(FS, nw, mode, &on, &st, err, sizeof err);
        CHECK(o != NULL, "mode %d: nothing relaxed (%s)", mode, err);
        if (!o) continue;
        for (size_t k = 0; k < sizeof want / sizeof *want; k++) {
            uint32_t id = id_named(o, on, want[k].name); int exp = mode == 1 ? want[k].m1 : want[k].m2;
            CHECK(id && relaxed(o, on, id) == exp, "mode %d: %s %s", mode, want[k].name, exp ? "not relaxed" : "relaxed");
        }
        CHECK(st.arith == (mode == 1 ? 5u : 9u), "mode %d: %u results relaxed", mode, st.arith);   // (and the unpack itself)
        if (val) CHECK(validate(o, on, mode == 1 ? "mode 1" : "mode 2"), "mode %d: not valid", mode);
        free(o);
    }
    { char err[160]; size_t on = 0; uint32_t bad[5] = {0x07230203, 0x10000, 0, 0, 0};
      CHECK(!vka_spv_relax(bad, 5, 1, &on, NULL, err, sizeof err) && err[0], "a module without a bound taken"); }
    const char *dir = getenv("DM_VK_SPV_DIR");
    if (dir) {
        DIR *d = opendir(dir); struct dirent *de; unsigned nmod = 0, nbad = 0; unsigned long long ar[3] = {0}, fl = 0, nfm = 0;
        while (d && (de = readdir(d))) {
            size_t ln = strlen(de->d_name); if (ln < 5 || strcmp(de->d_name + ln - 4, ".spv")) continue;
            char p[1024]; snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
            FILE *f = fopen(p, "rb"); if (!f) continue;
            fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
            uint32_t *w = sz > 20 ? malloc((size_t)sz) : NULL;
            if (!w || fread(w, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(w); continue; }
            fclose(f);
            int fs = 0; for (size_t i = 5; i < (size_t)sz / 4 && (w[i] & 0xffff) != 54; i += w[i] >> 16) { if (!(w[i] >> 16)) break; if ((w[i] & 0xffff) == 15 && w[i + 1] == 4) fs = 1; }
            if (!fs) { free(w); continue; }
            nmod++;
            for (int mode = 1; mode <= 2; mode++) {
                size_t on = 0; vka_relax_stats st; char err[160];
                uint32_t *o = vka_spv_relax(w, (size_t)sz / 4, mode, &on, &st, err, sizeof err);
                if (!o && err[0]) { nbad++; printf("  %s mode %d: %s\n", de->d_name, mode, err); }
                if (o && val && !validate(o, on, de->d_name)) nbad++;
                ar[mode] += st.arith; if (mode == 1) fl += st.floats;
                free(o);
            }
            int nf = vka_spv_fminmax(w, (size_t)sz / 4); nfm += (unsigned long long)nf;   // in place: last
            if (nf && val && !validate(w, (size_t)sz / 4, de->d_name)) nbad++;
            free(w);
        }
        if (d) closedir(d);
        printf("t_android_spvrelax: %u pixel modules of %s: float results relaxed, mode 1 %.1f %%, mode 2 %.1f %%; %llu NaN-exact min / max made F forms; %u refused or invalid\n", nmod, dir,
               fl ? 100.0 * (double)ar[1] / (double)fl : 0.0, fl ? 100.0 * (double)ar[2] / (double)fl : 0.0, nfm, nbad);
        CHECK(!nbad, "%u modules refused or invalid", nbad);
    }
    printf("t_android_spvrelax: %s%s\n", g_fail ? "FAILED" : "ok", val ? "" : " (no spirv-val: structure only)");
    return g_fail != 0;
}
