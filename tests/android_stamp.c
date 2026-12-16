// Same clock as profile::now() and Android SurfaceFlinger, including after
// the phone has slept. /proc/uptime includes suspend and is not comparable.
#include <stdio.h>
#include <time.h>

int main(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        return 1;
    printf("%lld%09ld\n", (long long)ts.tv_sec, ts.tv_nsec);
    return 0;
}
