// When a submission's part goes to the queue (dm/gfx/vk_android/vka_chunk.h): by draws or by recording time at a pass boundary, by draws inside a pass, never inside a pass
// of 16M pixels, never with fewer than VKC_GATE_KEEP + 1 parts left, and the clock read only where the time rule can apply
#include <stdio.h>
#include <stdint.h>
#include "../../gfx/vk_android/vka_chunk.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t g_ns; static int g_reads;
static uint64_t clk(void) { g_reads++; return g_ns; }

int main(void) {
    vkc_cfg c = {600, 1000, 600, 64};
    // the draw rule at a pass boundary, as before the time rule; one draw short is not due
    g_ns = 0; g_reads = 0;
    CHECK(vkc_due(&c, 600, 1, 0, 0, clk) == VKC_DRAWS, "600 draws at a boundary");
    CHECK(g_reads == 0, "the draw rule reads no clock");
    CHECK(vkc_due(&c, 599, 1, 0, 0, clk) == VKC_NONE, "599 draws, 0 us");
    // the time rule: a part recorded 1 ms with a few draws (a frame's post-processing passes) ends at the next boundary, not inside a pass, not with no draw
    g_ns = 1000000;
    CHECK(vkc_due(&c, 12, 1, 0, 0, clk) == VKC_TIME, "12 draws over 1 ms at a boundary");
    CHECK(vkc_due(&c, 0, 1, 0, 0, clk) == VKC_NONE, "no draw in the part: not cut by time");
    g_reads = 0;
    CHECK(vkc_due(&c, 12, 0, 1, 1920 * 1080, clk) == VKC_NONE, "inside a pass the time rule does not apply");
    CHECK(g_reads == 0, "no clock read for a draw inside a pass (%d)", g_reads);
    g_ns = 999999;
    CHECK(vkc_due(&c, 12, 1, 0, 0, clk) == VKC_NONE, "just under 1 ms");
    c.us = 0; g_ns = 50000000;
    CHECK(vkc_due(&c, 12, 1, 0, 0, clk) == VKC_NONE, "DM_VK_CHUNK_US=0: the time rule off");
    c.us = 1000; c.draws = 0;
    CHECK(vkc_due(&c, 5000, 1, 0, 0, clk) == VKC_TIME, "DM_VK_CHUNK=0: still cut by time");
    c.us = 0;
    CHECK(vkc_due(&c, 5000, 1, 0, 0, clk) == VKC_NONE, "DM_VK_CHUNK=0, DM_VK_CHUNK_US=0: one part (but for passes)");
    c.draws = 600; c.us = 1000;
    // inside a pass: DM_VK_CHUNK_PASS draws, a pass of 16M pixels never; not with no pass open over the draw's targets (a clear pending over them)
    CHECK(vkc_due(&c, 600, 0, 1, 1920 * 1080, clk) == VKC_PASS, "600 draws inside a 1080p pass");
    CHECK(vkc_due(&c, 599, 0, 1, 1920 * 1080, clk) == VKC_NONE, "599 draws inside a pass");
    CHECK(vkc_due(&c, 5000, 0, 1, 4096ull * 4096, clk) == VKC_NONE, "a 4096x4096 pass is never split inside");
    CHECK(vkc_due(&c, 5000, 0, 1, 4096ull * 4095, clk) == VKC_PASS, "just under 16M pixels");
    CHECK(vkc_due(&c, 5000, 0, 0, 0, clk) == VKC_NONE, "no pass open over the targets and not a boundary");
    c.pass = 0;
    CHECK(vkc_due(&c, 5000, 0, 1, 1920 * 1080, clk) == VKC_NONE, "DM_VK_CHUNK_PASS=0");
    c.pass = 600;
    // parts kept for gates: with VKC_GATE_KEEP parts left the rules stop; one more and they go on
    c.left = VKC_GATE_KEEP;
    CHECK(vkc_due(&c, 5000, 1, 0, 0, clk) == VKC_NONE && vkc_due(&c, 5000, 0, 1, 1920 * 1080, clk) == VKC_NONE, "no part left for the rules");
    c.left = VKC_GATE_KEEP + 1;
    CHECK(vkc_due(&c, 600, 1, 0, 0, clk) == VKC_DRAWS, "one part left for the rules");
    // a frame like Breath of the Wild's on the AYN Thor (3,730 draws at 2.75 us of recording each: passes of 40 draws, then 350 draws of post-processing and HUD in passes of
    // 2): under the draw rule alone a part is 1.65 ms of recording or more, and the passes after the last cut reach the GPU only at the commit; with the time rule no part
    // (the last one included) holds more than 1 ms of recording plus one pass
    for (int mode = 0; mode < 2; mode++) {
        vkc_cfg f = {600, mode ? 1000 : 0, 600, 64}; uint64_t in = 0, t0 = 0, longest = 0; int parts = 1;
        for (int d = 0; d <= 3730; d++) {
            uint64_t t = (uint64_t)d * 2750u; g_ns = t - t0;
            int boundary = d == 3730 || (d < 3380 ? d % 40 == 0 : d % 2 == 0);   // (3730: the commit)
            if (d == 3730 || vkc_due(&f, in, boundary, !boundary, 1920 * 1080, clk) != VKC_NONE) { if (t - t0 > longest) longest = t - t0; if (d < 3730) { parts++; f.left--; } in = 0; t0 = t; }
            in++;
        }
        if (!mode) CHECK(parts == 7 && longest >= 600 * 2750u, "draw rule: %d parts, the longest %.2f ms", parts, longest / 1e6);
        else CHECK(parts >= 10 && parts <= 64 - VKC_GATE_KEEP && longest <= 1000000u + 40 * 2750u, "time rule: %d parts, the longest %.2f ms", parts, longest / 1e6);
    }

    if (fails) { printf("t_android_chunk: %d failed\n", fails); return 1; }
    printf("t_android_chunk: ok\n");
    return 0;
}
