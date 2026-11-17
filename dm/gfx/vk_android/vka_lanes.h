// The order in which the parts of one submission go to the queue when consecutive parts are recorded on different encoder lanes (DM_VK_RECORD_THREADS, vka_enc.c,
// vka_exec.c part_submit). Part p (1, 2, ... in the submission) is recorded by lane p mod n; its submit waits until part p - 1 has gone to the queue. A lane waits only for a
// part queued before its own on another lane, and that lane never waits for it, so the lanes cannot wait for each other in a cycle. Free of Android and Vulkan so the
// unit test (dm/host/tests/t_android_lanes.c) can check it with threads
#ifndef VKA_LANES_H
#define VKA_LANES_H
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

static inline int vkl_lane_of(uint32_t part, int lanes) { return lanes > 1 ? (int)(part % (uint32_t)lanes) : 0; }
// Parts handed to the queue so far (0 at a submission's start, when no lane has work)
typedef struct { _Atomic uint32_t done; } vkl_order;
static inline void vkl_reset(vkl_order *o) { atomic_store_explicit(&o->done, 0, memory_order_release); }
// Waits (spinning a little, then on a futex) until every part before part `ord` has gone to the queue
static inline void vkl_wait(vkl_order *o, uint32_t ord) {
    for (uint32_t s = 0; atomic_load_explicit(&o->done, memory_order_acquire) + 1 < ord;) {
        if (++s < 2000) { __asm__ volatile("" ::: "memory"); continue; }
        uint32_t v = atomic_load(&o->done); if (v + 1 >= ord) break;
        struct timespec t = {0, 1000000}; syscall(SYS_futex, (uint32_t *)&o->done, FUTEX_WAIT_PRIVATE, v, &t, NULL, 0);
    }
}
static inline void vkl_done(vkl_order *o, uint32_t ord) {
    atomic_store_explicit(&o->done, ord, memory_order_release);
    syscall(SYS_futex, (uint32_t *)&o->done, FUTEX_WAKE_PRIVATE, 64, NULL, NULL, 0);
}
#endif
