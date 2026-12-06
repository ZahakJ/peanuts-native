// PEANUTS(upstream-candidate): depth feedback loop keep-pass decision without VK_EXT_attachment_feedback_loop_layout (vka_draw.c).
#ifndef VKA_DLOOP_H
#define VKA_DLOOP_H

typedef enum {
    VKA_DREAD_NONE = 0,
    VKA_DREAD_MARK = 1,
    VKA_DREAD_KEEP = 2
} vka_dread_act;

// Decide whether a depth-sampling draw sets R.dread (VKA_DREAD_MARK) or keeps the pass open (VKA_DREAD_KEEP).
// Read-only depth samplers (ds && !dw_d) always mark R.dread; simultaneous depth read+write draws (ds && dw_d)
// keep the pass open when VK_EXT_attachment_feedback_loop_layout is active (fb_loop) or when DM_VK_DLOOP_KEEP=1.
static inline vka_dread_act vka_dloop_action(int ds, int dw_d, int fb_loop, int dloop_keep) {
    if (!ds) return VKA_DREAD_NONE;
    if (dw_d && (fb_loop || dloop_keep)) return VKA_DREAD_KEEP;
    return VKA_DREAD_MARK;
}

#endif
