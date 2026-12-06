// PEANUTS: unit tests for vka_dloop_action (vka_dloop.h, DM_VK_DLOOP_KEEP).
#include "../../gfx/vk_android/vka_dloop.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    // All 16 combinations of (ds, dw_d, fb_loop, dloop_keep).
    for (int ds = 0; ds <= 1; ds++) {
        for (int dw_d = 0; dw_d <= 1; dw_d++) {
            for (int fb = 0; fb <= 1; fb++) {
                for (int keep = 0; keep <= 1; keep++) {
                    vka_dread_act got = vka_dloop_action(ds, dw_d, fb, keep);
                    vka_dread_act want = !ds ? VKA_DREAD_NONE
                                             : (dw_d && (fb || keep)) ? VKA_DREAD_KEEP
                                                                      : VKA_DREAD_MARK;
                    assert(got == want);
                }
            }
        }
    }

    // Default (dloop_keep=0) without fb_loop marks R.dread on simultaneous depth read+write.
    assert(vka_dloop_action(1, 1, 0, 0) == VKA_DREAD_MARK);
    // Opt-in (dloop_keep=1) without fb_loop keeps the pass open on simultaneous depth read+write.
    assert(vka_dloop_action(1, 1, 0, 1) == VKA_DREAD_KEEP);
    // Read-only depth sampler (dw_d=0) always marks R.dread even when dloop_keep=1 or fb_loop=1.
    assert(vka_dloop_action(1, 0, 0, 1) == VKA_DREAD_MARK);
    assert(vka_dloop_action(1, 0, 1, 1) == VKA_DREAD_MARK);

    printf("t_android_dloop: ok\n");
    return 0;
}
