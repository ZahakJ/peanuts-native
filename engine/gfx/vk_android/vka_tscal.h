// The GPU timestamp period measured against the host clock (vka_dev.c ts_calibrate, DM_VK_TS_CAL): three timestamps t[] written by three submissions, each at host time
// host[] (ns, the middle of its submit and fence wait). The two halves must agree within 5 % and the counter run between 1 MHz and 1 GHz (a counter slower than 1 MHz,
// such as 8,093 ns a tick, is refused); then a period more than 10 % off the driver's rep is replaced. Tested by engine/host/tests/t_android_tscal.c
#ifndef VKA_TSCAL_H
#define VKA_TSCAL_H
#include <math.h>
#include <stdint.h>

enum { VKA_TS_UNUSABLE, VKA_TS_DRIVER, VKA_TS_MEASURED };
// the choice; *meas the measured period over the whole span, *m1 / *m2 its halves (ns a tick; set whenever the ticks rise)
static int vka_ts_pick(const double host[3], const uint64_t t[3], double rep, double *meas, double *m1, double *m2) {
    *meas = *m1 = *m2 = 0;
    if (t[1] <= t[0] || t[2] <= t[1] || !(host[1] > host[0]) || !(host[2] > host[1])) return VKA_TS_UNUSABLE;
    *m1 = (host[1] - host[0]) / (double)(t[1] - t[0]); *m2 = (host[2] - host[1]) / (double)(t[2] - t[1]);
    *meas = (host[2] - host[0]) / (double)(t[2] - t[0]);
    if (fabs(*m1 / *m2 - 1) > 0.05 || *meas < 1.0 || *meas > 1000.0) return VKA_TS_UNUSABLE;
    return rep > 0 && fabs(*meas / rep - 1) <= 0.10 ? VKA_TS_DRIVER : VKA_TS_MEASURED;
}
#endif
