#define _POSIX_C_SOURCE 200809L
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

/* Process-wide atomic slots for shared block handles: 0..7 Volume, 16..23 BoundedPool. */
static _Atomic uint64_t g_bs3_blk_slots[32];
static _Atomic uint64_t g_bs3_blk_rr;

void bs3_blk_slot_store(uint32_t idx, uint64_t val) {
    if (idx < 32u) {
        atomic_store_explicit(&g_bs3_blk_slots[idx], val, memory_order_release);
    }
}

uint64_t bs3_blk_slot_load(uint32_t idx) {
    return idx < 32u ? atomic_load_explicit(&g_bs3_blk_slots[idx], memory_order_acquire) : 0ull;
}

uint64_t bs3_blk_slot_next_rr(void) {
    return atomic_fetch_add_explicit(&g_bs3_blk_rr, 1ull, memory_order_relaxed);
}

/* Monotonic milliseconds since boot (including suspend) via CLOCK_BOOTTIME.
   Returns 0 only on error or overflow; valid boot time is clamped to >= 1. */
uint64_t bs3_boottime_ms(void) {
#ifndef CLOCK_BOOTTIME
    return 0ULL;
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
