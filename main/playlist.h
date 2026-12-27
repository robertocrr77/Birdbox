#pragma once
#include <stdbool.h>
#include <stdint.h>

static inline unsigned playlist_after(unsigned track)
{
    return track == UINT32_MAX ? 1 : track + 1;
}

// Only a missing numbered file marks the end. Never retry track 1 in a loop.
static inline bool playlist_wrap(unsigned *track, bool missing)
{
    if (!missing || *track == 1) return false;
    *track = 1;
    return true;
}
