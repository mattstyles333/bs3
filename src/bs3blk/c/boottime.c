#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <time.h>

/* Monotonic milliseconds since boot (including suspend) via CLOCK_BOOTTIME.
   Returns 0 only on error or overflow; valid boot time is clamped to >= 1. */
uint64_t bs3_boottime_ms(void) {
#ifndef CLOCK_BOOTTIME
#error "CLOCK_BOOTTIME is required"
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        return 0;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
        return 0;
    }
    if ((uint64_t)ts.tv_sec > (UINT64_MAX - 999ULL) / 1000ULL) {
        return 0;
    }
    uint64_t ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    return ms == 0 ? 1ULL : ms;
#endif
}
