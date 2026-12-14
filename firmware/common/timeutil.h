// Wrap-safe 32-bit millisecond deadline helpers (valid for intervals < 2^31 ms, ~24.8 days).
#pragma once

#include <stdbool.h>
#include <stdint.h>

static inline bool time_before(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

static inline bool time_reached(uint32_t now, uint32_t target)
{
    return (int32_t)(now - target) >= 0;
}

static inline uint32_t time_remaining(uint32_t now, uint32_t target)
{
    return time_before(now, target) ? (target - now) : 0u;
}

static inline void time_min_wait(uint32_t *wait, uint32_t now, uint32_t target)
{
    uint32_t rem = time_remaining(now, target);
    if (rem < *wait) {
        *wait = rem;
    }
}

static inline void time_min_deadline(uint32_t *next, uint32_t target)
{
    if (time_before(target, *next)) {
        *next = target;
    }
}
