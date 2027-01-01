#pragma once

#include <stdbool.h>

enum starfish_cache_action { SF_RUN, SF_CHECK_OUTPUT, SF_REFILL };

// The demux reader can advance by 1.6 s while the picture is stopped.
// Measure from the held picture to the buffered end, including that data.
static inline double starfish_reserve(double duration, double end, double held)
{
    return end > held ? end - held : (duration > 0 ? duration : 0);
}

// A provisional sample is enough to uncork existing PCM on the first
// advance. Waiting for rate estimation would introduce a quarter-second lag.
static inline bool starfish_audio_ready(bool valid, double pts, double held)
{
    return valid && pts > held;
}

// During a hold, changes in buffered time measure the delivered media rate.
// Bank the missing part of ten seconds of viewing. Idle/full and EOF remain
// unconditional exits when the cache cannot hold the requested duration.
static inline double starfish_refill(double minimum, double speed,
                                     double gained, double elapsed)
{
    if (elapsed < 0.5 || gained < 0 || minimum <= 0)
        return minimum;
    double deficit = 10 * (speed - gained / elapsed);
    return deficit > minimum ? deficit : minimum;
}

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
