// When the submission being recorded hands its part so far to the queue (vka_exec.c chunk_check, "A long submission goes to the queue in parts"): the decision before each
// draw, free of Android and Vulkan so the Mac's unit test (dm/host/tests/t_android_chunk.c) can check it. A part ends
//   - at a pass boundary (the draw opens a pass: none is open over its targets and no clear waits for them) once it holds DM_VK_CHUNK draws (by draws), or once it has been
//     recorded for DM_VK_CHUNK_US microseconds and holds a draw (by recording time). The time rule is what reaches a frame's tail: its post-processing and lighting passes
//     have few draws each and are recorded in a millisecond or two, but carry much of the frame's GPU time, and under the draw rule alone they went to the queue only at the
//     commit, after the whole frame was recorded (the GPU end then came that GPU time after the recording, not alongside it);
//   - inside a pass over the draw's targets once it holds DM_VK_CHUNK_PASS draws, unless the pass covers 16M pixels or more (its attachments stored and loaded again).
// A submission has NCHUNK + 1 parts at most. The rules above stop VKC_GATE_KEEP parts short of that: a gate (vka_rp_gate, a GPU wait on the CPU) needs a part of its own
// so that only the commands after the wait wait for the gate; with none left the work before the wait would wait for it too
#ifndef VKA_CHUNK_H
#define VKA_CHUNK_H
#include <stdint.h>

enum { VKC_NONE, VKC_DRAWS, VKC_TIME, VKC_PASS, VKC_GATE, VKC_N };   // why a part ended (VKC_GATE: vka_rp_gate, counted by the caller)
enum { VKC_GATE_KEEP = 8 };
typedef struct {
    int draws, us, pass;   // DM_VK_CHUNK, DM_VK_CHUNK_US, DM_VK_CHUNK_PASS (<= 0: that rule off)
    int left;              // parts the submission may still be cut into (NCHUNK - parts cut so far)
} vkc_cfg;
// in: draws in the part in progress; boundary: the draw opens a pass (vka_rp_split_ok); in_pass: a pass over the draw's targets is open (vka_rp_open_for); area: that pass's
// pixels; part_ns: how long the part has been recorded, read only when the time rule can apply (the caller passes a function, so no clock is read for draws inside a pass)
static inline int vkc_due(const vkc_cfg *c, uint64_t in, int boundary, int in_pass, uint64_t area, uint64_t (*part_ns)(void)) {
    if (c->left <= VKC_GATE_KEEP) return VKC_NONE;
    if (boundary) {
        if (c->draws > 0 && in >= (uint64_t)c->draws) return VKC_DRAWS;
        if (c->us > 0 && in > 0 && part_ns && part_ns() >= (uint64_t)c->us * 1000u) return VKC_TIME;
        return VKC_NONE;
    }
    if (c->pass > 0 && in >= (uint64_t)c->pass && in_pass && area < (16ull << 20)) return VKC_PASS;
    return VKC_NONE;
}
#endif
