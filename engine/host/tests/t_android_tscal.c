// The GPU timestamp period measured at device creation (engine/gfx/vk_android/vka_tscal.h; vka_dev.c ts_calibrate): three timestamps 50 ms apart on the host clock. Turnip T30
// reports 33.11 ns a tick for its 19.2 MHz counter (52.08 ns): the measured period replaces it; a driver within 10 % keeps its own; halves that disagree, a counter outside
// 1 MHz to 1 GHz and ticks that do not rise are refused, whatever the driver reports
#include <stdio.h>
#include <stdint.h>
#include "../../gfx/vk_android/vka_tscal.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static int pick(double h1, double h2, double tick_ns, double jitter, double rep, double *meas) {   // timestamps at host 0, h1, h2 ms of a counter of tick_ns, the last one jitter ns late
    double host[3] = {1e9, 1e9 + h1 * 1e6, 1e9 + h2 * 1e6};
    uint64_t t[3] = {1000000, 1000000 + (uint64_t)(h1 * 1e6 / tick_ns), 1000000 + (uint64_t)((h2 * 1e6 + jitter) / tick_ns)};
    double m1, m2; return vka_ts_pick(host, t, rep, meas, &m1, &m2);
}

int main(void) {
    double m;
    CHECK(pick(50, 100, 1e9 / 19.2e6, 0, 33.112583, &m) == VKA_TS_MEASURED && fabs(m - 52.083) < 0.01, "T30: 33.11 reported, 19.2 MHz measured: %.3f", m);
    CHECK(pick(50, 100, 1e9 / 19.2e6, 300e3, 33.112583, &m) == VKA_TS_MEASURED, "T30 with 0.3 ms of jitter in one half: %.3f", m);
    CHECK(pick(50, 100, 1e9 / 19.2e6, 0, 52.083332, &m) == VKA_TS_DRIVER, "a driver that reports 52.08: its own");
    CHECK(pick(50, 100, 1e9 / 19.2e6, 0, 50.0, &m) == VKA_TS_DRIVER, "within 10 %%: the driver's");
    CHECK(pick(50, 100, 1.0, 0, 1.0, &m) == VKA_TS_DRIVER, "a 1 GHz counter that says so");
    CHECK(pick(50, 100, 1e9 / 19.2e6, 5e6, 33.112583, &m) == VKA_TS_UNUSABLE, "one half 10 %% off the other: refused");
    CHECK(pick(50, 100, 8093.0, 0, 33.112583, &m) == VKA_TS_UNUSABLE, "8,093 ns a tick (under 1 MHz): refused");
    CHECK(pick(50, 100, 0.5, 0, 0.5, &m) == VKA_TS_UNUSABLE, "a 2 GHz counter: refused");
    double host[3] = {0, 50e6, 100e6}, m1, m2;
    uint64_t still[3] = {5, 5, 9}, back[3] = {9, 5, 3};
    CHECK(vka_ts_pick(host, still, 33.1, &m, &m1, &m2) == VKA_TS_UNUSABLE && m == 0, "ticks that do not rise");
    CHECK(vka_ts_pick(host, back, 33.1, &m, &m1, &m2) == VKA_TS_UNUSABLE, "ticks that go back");
    printf(fails ? "t_android_tscal: %d failures\n" : "t_android_tscal: ok\n", fails);
    return fails != 0;
}
