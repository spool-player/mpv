#pragma once

#include <stdint.h>

struct starfish_rate_change {
    double old_speed;
    int64_t until_ns;
};

// The front of the audio queue still carries the old media time per sample.
static inline double starfish_queued_time(struct starfish_rate_change rate, int64_t now,
                                         double delay, double speed)
{
    double old = (rate.until_ns - now) / 1e9;
    if (old <= 0)
        return delay * speed;
    if (old >= delay)
        return delay * rate.old_speed;
    return old * rate.old_speed + (delay - old) * speed;
}
