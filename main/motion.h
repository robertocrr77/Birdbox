#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "light_policy.h"

// Called for one fresh PIR rise. A stuck HIGH must not keep the CPU awake
// indefinitely while the room is dark. Bright motion has no minimum hold.
#define PIR_DARK_TIMEOUT_US 3000000LL
typedef enum { PIR_IGNORE, PIR_CHECK_LIGHT, PIR_PLAY } pir_action_t;

static inline pir_action_t pir_action(bool same_pulse, int64_t elapsed_us,
                                      bool valid, light_policy_t light)
{
    if (!same_pulse || !valid || elapsed_us >= PIR_DARK_TIMEOUT_US) return PIR_IGNORE;
    return light_allows_start(light, valid) ? PIR_PLAY : PIR_CHECK_LIGHT;
}

// Zero means no measurement in older records. Bit 15 marks a lower bound.
static inline uint16_t motion_encode(uint64_t us, bool still_high)
{
    uint64_t ms = us / 1000;
    if (ms > 32766) return UINT16_MAX;
    return (uint16_t)((ms + 1) | (still_high ? 0x8000 : 0));
}
