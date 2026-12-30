#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <time.h>

/* Monotonic milliseconds since boot (including suspend).
   Falls back to CLOCK_MONOTONIC only if CLOCK_BOOTTIME fails; returns 0 only on total failure. */
uint64_t bs3_boottime_ms(void) {
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
            return 0;
        }
    }
#else
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
#endif
    if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}
