/*
 * clock.h — Host-only Mach monotonic clock shim.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_HOST_SHIM_CLOCK_H
#define NINPIA_HOST_SHIM_CLOCK_H

#include <stdint.h>
#include <time.h>

static inline uint64_t mach_absolute_time() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static inline void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) {
    if (result) *result = abstime;
}

#endif /* NINPIA_HOST_SHIM_CLOCK_H */
