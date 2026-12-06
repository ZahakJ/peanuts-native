// PEANUTS: vka_imgdecl.h vkid_spv_scan: a module's storage images at set 0 with their declared VkFormats, the set 1 image left out, a wrong magic word returns 0
#include <stdio.h>
#include <string.h>
#include "../../gfx/vk_android/vka_imgdecl.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// Hand-assembled module: decorations first, then the types, then the variables. Bound 11.
// A (%8): r32ui, set 0 binding 1. B (%9): rgba8, set 0 binding 3. C (%10): r32ui, set 1 binding 2 (left out).
static const uint32_t mod[] = {
    0x07230203u, 0x00010000u, 0u, 11u, 0u,
    (4u << 16) | 71u, 8u, 33u, 1u,      // OpDecorate %8 Binding 1
    (4u << 16) | 71u, 8u, 34u, 0u,      // OpDecorate %8 DescriptorSet 0
    (4u << 16) | 71u, 9u, 33u, 3u,      // OpDecorate %9 Binding 3
    (4u << 16) | 71u, 9u, 34u, 0u,      // OpDecorate %9 DescriptorSet 0
    (4u << 16) | 71u, 10u, 33u, 2u,     // OpDecorate %10 Binding 2
    (4u << 16) | 71u, 10u, 34u, 1u,     // OpDecorate %10 DescriptorSet 1
    (3u << 16) | 22u, 1u, 32u,          // OpTypeFloat %1 32
    (9u << 16) | 25u, 2u, 1u, 1u, 0u, 0u, 0u, 2u, 33u,   // OpTypeImage %2 float 2D, Sampled 2, R32ui
    (9u << 16) | 25u, 3u, 1u, 1u, 0u, 0u, 0u, 2u, 4u,    // OpTypeImage %3 float 2D, Sampled 2, Rgba8
    (9u << 16) | 25u, 4u, 1u, 1u, 0u, 0u, 0u, 2u, 33u,   // OpTypeImage %4 float 2D, Sampled 2, R32ui
    (4u << 16) | 32u, 5u, 0u, 2u,       // OpTypePointer %5 UniformConstant %2
    (4u << 16) | 32u, 6u, 0u, 3u,       // OpTypePointer %6 UniformConstant %3
    (4u << 16) | 32u, 7u, 0u, 4u,       // OpTypePointer %7 UniformConstant %4
    (4u << 16) | 59u, 5u, 8u, 0u,       // OpVariable %8 (A)
    (4u << 16) | 59u, 6u, 9u, 0u,       // OpVariable %9 (B)
    (4u << 16) | 59u, 7u, 10u, 0u,      // OpVariable %10 (C)
};
#define MOD_N (sizeof mod / sizeof mod[0])

int main(void) {
    vkid_tab t;
    int n = vkid_spv_scan(mod, MOD_N, &t);
    CHECK(n == 2, "two storage images at set 0, got %d", n);
    CHECK(vkid_find(&t, 1) == 98, "binding 1 (r32ui) is VK_FORMAT_R32_UINT 98, got %u", vkid_find(&t, 1));
    CHECK(vkid_find(&t, 3) == 37, "binding 3 (rgba8) is VK_FORMAT_R8G8B8A8_UNORM 37, got %u", vkid_find(&t, 3));
    CHECK(vkid_find(&t, 2) == 0, "binding 2 (set 1) is left out, got %u", vkid_find(&t, 2));

    CHECK(vkid_vk_format(0) == 0, "Unknown maps to 0, got %u", vkid_vk_format(0));
    CHECK(vkid_vk_format(33) == 98, "SPIR-V R32ui (33) maps to 98, got %u", vkid_vk_format(33));
    CHECK(vkid_vk_format(4) == 37, "SPIR-V Rgba8 (4) maps to 37, got %u", vkid_vk_format(4));

    uint32_t bad[MOD_N];
    memcpy(bad, mod, sizeof mod);
    bad[0] = 0x07230204u;   // wrong magic
    CHECK(vkid_spv_scan(bad, MOD_N, &t) == 0, "wrong magic returns 0");

    printf("t_android_imgdecl: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
