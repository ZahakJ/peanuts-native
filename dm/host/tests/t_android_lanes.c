// The order of a submission's parts across encoder lanes (dm/gfx/vk_android/vka_lanes.h): parts recorded on several threads, part p on lane p mod n, each lane taking its
// parts in order and "submitting" each after a random amount of work; the queue must see 1, 2, 3, ... in every round, for 1 to 4 lanes, and a new round (reset) starts at 1
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../gfx/vk_android/vka_lanes.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { PARTS = 64, ROUNDS = 40 };
static vkl_order g_o;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_log[PARTS], g_nlog;
typedef struct { int lane, lanes; unsigned seed; } arg_t;
static void *lane_main(void *a_) {
    arg_t *a = a_;
    for (uint32_t p = 1; p <= PARTS; p++) {
        if (vkl_lane_of(p, a->lanes) != a->lane) continue;
        struct timespec t = {0, (long)(rand_r(&a->seed) % 200) * 1000}; nanosleep(&t, NULL);   // recording the part
        vkl_wait(&g_o, p);
        pthread_mutex_lock(&g_mu); g_log[g_nlog++] = p; pthread_mutex_unlock(&g_mu);   // its submit
        vkl_done(&g_o, p);
    }
    return NULL;
}
int main(void) {
    CHECK(vkl_lane_of(5, 1) == 0 && vkl_lane_of(5, 2) == 1 && vkl_lane_of(6, 3) == 0 && vkl_lane_of(7, 4) == 3, "lane of a part");
    for (int lanes = 1; lanes <= 4; lanes++)
        for (int r = 0; r < ROUNDS; r++) {
            vkl_reset(&g_o); g_nlog = 0;
            pthread_t th[4]; arg_t a[4];
            for (int i = 0; i < lanes; i++) { a[i] = (arg_t){i, lanes, (unsigned)(r * 31 + i * 7 + lanes)}; pthread_create(&th[i], NULL, lane_main, &a[i]); }
            for (int i = 0; i < lanes; i++) pthread_join(th[i], NULL);
            int ok = g_nlog == PARTS; for (uint32_t i = 0; ok && i < PARTS; i++) ok = g_log[i] == i + 1;
            CHECK(ok, "%d lanes, round %d: %u parts submitted, out of order", lanes, r, g_nlog);
            CHECK(atomic_load(&g_o.done) == PARTS, "all parts done");
        }
    if (fails) { printf("t_android_lanes: %d failed\n", fails); return 1; }
    printf("t_android_lanes: ok\n");
    return 0;
}
