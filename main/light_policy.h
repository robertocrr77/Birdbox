#pragma once
#include <stdbool.h>

// GPIO14 -> 100k -> GPIO4 -> LDR -> GND. Brighter means lower voltage.
// One cutoff for starting and continuing playback. Invalid samples fail closed.
#define LIGHT_ON_MAX_MV 600

static inline bool light_is_on(bool valid, int mv)
{
    return valid && mv >= 0 && mv <= LIGHT_ON_MAX_MV;
}
