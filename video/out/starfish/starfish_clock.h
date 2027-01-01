#pragma once

#include <stdbool.h>
#include <stdint.h>

// Starfish reports the PTS of the displayed frame. Observe at least 250 ms
// of media at slow speeds so one frame of rounding still fits the 20% band.
static inline bool starfish_clock_window_complete(int64_t elapsed_ns, int rate_millis)
{
    return elapsed_ns >= 250000000 && elapsed_ns * (rate_millis / 1000.0) >= 250000000;
}

static inline bool starfish_clock_rate_stable(double observed, int rate_millis)
{
    double expected = rate_millis / 1000.0;
    return observed >= expected * 0.80 && observed <= expected * 1.20;
}
