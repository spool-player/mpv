#pragma once

#include <stdbool.h>

enum starfish_cache_action { SF_RUN, SF_CHECK_OUTPUT, SF_REFILL };

// A long refill after repeated starvation must not turn into a high entry
// threshold. Only probe the output near the end of the demuxer's reserve.
static inline enum starfish_cache_action starfish_cache_action(
    bool holding, bool playing, bool paused, bool seeking, bool idle,
    double seconds, double target, double speed)
{
    if (!playing || paused || seeking || idle || target <= 0 || seconds >= target)
        return SF_RUN;
    if (holding)
        return SF_REFILL;
    return seconds <= 0.100 * speed ? SF_CHECK_OUTPUT : SF_RUN;
}
