#pragma once

#include <stdbool.h>
#include <stdint.h>

enum starfish_preroll { SF_PREROLL_OFF, SF_PREROLL_PLAY, SF_PREROLL_SEEK };
enum starfish_cache_action { SF_RUN, SF_CHECK_OUTPUT, SF_REFILL };

// The demux reader can advance by 1.6 s while the picture is stopped.
// Measure from the held picture to the buffered end, including that data.
static inline double starfish_reserve(double duration, double end, double held)
{
    return end > held ? end - held : (duration > 0 ? duration : 0);
}

// A provisional sample is enough to start freshly trimmed PCM on the first
// advance. Waiting for rate estimation would introduce a quarter-second lag.
static inline bool starfish_audio_ready(bool valid, double pts, double held)
{
    return valid && pts > held;
}

// A split AO waits for the first moving picture, one frame past the trim
// point. Prime for that frame, allowing 1 ms for rounded packet timestamps
// so the start gate doesn't defer sound by another whole frame.
static inline double starfish_audio_prime_pts(double target, double delay, double fps)
{
    double advance = fps >= 20 && fps <= 120 ? 1 / fps - 0.001 : 0;
    return target - delay + advance;
}

// Compare contiguous bytes with the film bitrate, or use the growth of
// playable time when there is no declared bitrate. Ignore connection warmup
// once it falls outside the last 1-2 seconds.
struct starfish_delivery {
    struct {
        double time, reserve;
        uint64_t bytes, reordered;
    } samples[8];
    int count;
    int64_t stream;
    double rate, received_rate;
    bool nearby;
    double reordered; // seconds behind a gap, never playable reserve
};

static inline void starfish_sample(struct starfish_delivery *d, double now,
                                   double reserve, int64_t stream, uint64_t bytes,
                                   uint64_t reordered, double bitrate)
{
    if (d->stream != stream) {
        d->count = 0;
        d->stream = stream;
    }
    // Keep the closest sample at least a second old. Discard a stale
    // window entirely after a pause or long gap in the measurements.
    int skip = 0;
    while (skip < d->count && (now - d->samples[skip].time > 1.6 ||
                              d->count - skip == 8 ||
                              (skip + 1 < d->count && now - d->samples[skip + 1].time >= 1)))
        skip++;
    for (int i = skip; skip && i < d->count; i++)
        d->samples[i - skip] = d->samples[i];
    d->count -= skip;
    int i = d->count++;
    d->samples[i].time = now;
    d->samples[i].bytes = bytes;
    d->samples[i].reordered = reordered;
    d->samples[i].reserve = reserve;
    double elapsed = now - d->samples[0].time;
    double gained = bitrate > 0 && bytes >= d->samples[0].bytes
        ? (bytes - d->samples[0].bytes) * 8.0 / bitrate
        : reserve - d->samples[0].reserve;
    d->rate = elapsed >= 0.5 && gained >= 0 ? gained / elapsed : -1;
    d->reordered = bitrate > 0 ? reordered * 8.0 / bitrate : 0;
    // A gap closing transfers bytes from reordered to ordered. Count
    // only the net gain across both when estimating incoming traffic.
    double change = (double)reordered - d->samples[0].reordered;
    d->received_rate = d->rate >= 0 && bitrate > 0
        ? (gained + change * 8 / bitrate) / elapsed : -1;
}

// Bank a slow line's shortfall over ten seconds. Once ordered delivery
// clearly outruns playback, even a repeat stall needs only a second.
static inline double starfish_refill(double minimum, double speed, double rate)
{
    if (rate < 0 || minimum <= 0)
        return minimum;
    if (rate >= 1.2 * speed)
        return speed;
    double deficit = 10 * (speed - rate);
    return deficit > minimum ? deficit : minimum;
}

// Half a second is enough to cover the decoder starting on a short path.
// A distant opening can have the same first half-second and then stall.
// Keep the normal refill rule once we can measure delivery, and on replays.
static inline double starfish_wait_seconds(const struct starfish_delivery *d,
                                           double minimum, double speed,
                                           enum starfish_preroll preroll)
{
    if (preroll && d->nearby && d->rate < 0 && minimum > 0.5 * speed)
        return 0.5 * speed;
    if (!preroll || d->nearby || minimum <= 0)
        return starfish_refill(minimum, speed, d->rate);

    // A late piece can release a whole second in one burst. If another
    // second is still stuck behind the front, bank two playable seconds
    // unless the last window delivered both playback and a second spare.
    bool gap = d->reordered >= speed &&
               (d->rate < 2 * speed || d->received_rate < 1.2 * speed);
    // A growing queue also makes the ordered deficit look too large.
    // Allow for that only while the front is still making progress.
    double rate = gap && d->rate > 0 && d->received_rate > d->rate ? d->received_rate : d->rate;
    double target = starfish_refill(minimum, speed, rate);
    // After a distant seek, one fast window can hide the next shortfall
    // even when the queue behind the missing piece has already drained.
    if ((preroll == SF_PREROLL_SEEK || gap) && target < 2 * speed)
        return 2 * speed;
    return target;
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
