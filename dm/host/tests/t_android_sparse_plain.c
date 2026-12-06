// PEANUTS: unit test for dm/gfx/vk_android/vka_sparse_plain.h (profile sparse_plain_all, DM_VK_SPARSE_PLAIN_ALL):
// default (all_on=0) keeps every existing game on block-compressed-only SPARSE plain tracking and 2D-only mip mirroring;
// sparse_plain_all on extends tracking to uncompressed formats and mip mirroring to 2D_ARRAY / SPARSE plain-pool destinations.
#include <stdio.h>
#include "../../gfx/vk_android/vka_sparse_plain.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
    // sparse_plain_track_format(comp, track_on, all_on)
    CHECK(sparse_plain_track_format(1, 1, 0) == 1, "compressed SPARSE plain texture must stay tracked with sparse_plain_all off (Kakarot #298)");
    CHECK(sparse_plain_track_format(0, 1, 0) == 0, "uncompressed SPARSE plain texture must not be tracked with sparse_plain_all off");
    CHECK(sparse_plain_track_format(0, 1, 1) == 1, "uncompressed SPARSE plain texture must be tracked with sparse_plain_all on");
    CHECK(sparse_plain_track_format(1, 1, 1) == 1, "compressed SPARSE plain texture must stay tracked with sparse_plain_all on");
    CHECK(sparse_plain_track_format(1, 0, 1) == 0, "DM_VK_SPARSE_PLAIN_TRACK=0 must disable compressed tracking even with sparse_plain_all on");
    CHECK(sparse_plain_track_format(0, 0, 1) == 0, "DM_VK_SPARSE_PLAIN_TRACK=0 must disable uncompressed tracking even with sparse_plain_all on");

    // sparse_plain_mirror_target(is_2d, is_2d_array, all_on)
    CHECK(sparse_plain_mirror_target(1, 0, 0) == 1, "2D texture must be mirrorable with sparse_plain_all off");
    CHECK(sparse_plain_mirror_target(0, 1, 0) == 0, "2D_ARRAY texture must not be mirrored with sparse_plain_all off");
    CHECK(sparse_plain_mirror_target(0, 1, 1) == 1, "2D_ARRAY texture must be mirrorable with sparse_plain_all on");
    CHECK(sparse_plain_mirror_target(0, 0, 1) == 0, "other targets (3D/CUBE) must not be mirrored even with sparse_plain_all on");

    // sparse_plain_mirror_dst(sparse, track_on, all_on)
    CHECK(sparse_plain_mirror_dst(1, 1, 0) == 0, "SPARSE plain destination must not bypass registration with sparse_plain_all off");
    CHECK(sparse_plain_mirror_dst(1, 1, 1) == 1, "SPARSE plain destination must qualify with sparse_plain_all on");
    CHECK(sparse_plain_mirror_dst(0, 1, 1) == 0, "non-SPARSE destination must not qualify through sparse_plain_mirror_dst");
    CHECK(sparse_plain_mirror_dst(1, 0, 1) == 0, "DM_VK_SPARSE_PLAIN_TRACK=0 must disable SPARSE plain destination mirroring");

    printf("%s: %s\n", __FILE__, fails ? "FAILED" : "ok");
    return fails != 0;
}
