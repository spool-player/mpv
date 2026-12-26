#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

struct starfish_rate_change {
    int64_t at_ns;
    double speed;
};

struct starfish_rates {
    double playing;
    unsigned count;
    struct starfish_rate_change pending[12];
};

static inline void starfish_schedule_rate(struct starfish_rates *rates,
                                          double previous, double speed, int64_t at_ns)
{
    if (!rates->count)
        rates->playing = previous;
    // The same queue boundary can be sampled twice before more audio is
    // produced. Coalesce those commands, or the newest pair on overflow.
    int last = (int)rates->count - 1;
    if (last >= 0 && at_ns <= rates->pending[last].at_ns) {
        rates->pending[last].speed = speed;
        return;
    }
    if (rates->count < sizeof(rates->pending) / sizeof(rates->pending[0]))
        rates->count++;
    rates->pending[rates->count - 1] = (struct starfish_rate_change){at_ns, speed};
}

static inline bool starfish_advance_rate(struct starfish_rates *rates, int64_t now)
{
    if (!rates->count || now < rates->pending[0].at_ns)
        return false;
    rates->playing = rates->pending[0].speed;
    rates->count--;
    memmove(rates->pending, rates->pending + 1, rates->count * sizeof(rates->pending[0]));
    return true;
}

// Sum media time over all tempo changes still in the output queue.
static inline double starfish_queued_time(const struct starfish_rates *rates,
                                         int64_t now, double delay, double speed)
{
    double media = 0;
    double elapsed = 0;
    double rate = rates->playing;
    for (unsigned i = 0; i < rates->count; i++) {
        double end = (rates->pending[i].at_ns - now) / 1e9;
        if (end >= delay)
            return media + (delay - elapsed) * rate;
        if (end > elapsed) {
            media += (end - elapsed) * rate;
            elapsed = end;
        }
        rate = rates->pending[i].speed;
    }
    return media + (delay - elapsed) * speed;
}

// Measure only advancing frame timestamps. A failed SDK call alone does not
// tell us whether the hardware changed rate.
struct starfish_rate_probe {
    double requested, confirmed, prior;
    int realign_direction;
    bool active, hold, logged;
    int64_t start_ns, base_ns, last_ns, next_poll_ns;
    double start_pts, base_pts, previous;
};

static inline void starfish_probe_begin(struct starfish_rate_probe *p, double requested)
{
    *p = (struct starfish_rate_probe){
        .requested = requested,
        .confirmed = p->confirmed > 0 ? p->confirmed : 1.0,
        .prior = p->confirmed > 0 ? p->confirmed : 1.0,
        .active = true,
        .hold = true,
    };
}

static inline void starfish_probe_interrupt(struct starfish_rate_probe *p)
{
    p->start_ns = p->base_ns = p->last_ns = 0;
    p->previous = 0;
    p->realign_direction = 0;
    p->hold = false;
}

// A small rate error can pass the probe but still outrun the resampler.
// Require two hard corrections in the same direction without interruption.
static inline double starfish_probe_realign(struct starfish_rate_probe *p, int direction)
{
    if (p->active || !p->prior || p->requested == p->prior)
        return 0;
    if (p->realign_direction != direction) {
        p->realign_direction = direction;
        return 0;
    }
    p->requested = p->confirmed = p->prior;
    return p->prior;
}

// Return a fallback speed once, only after two independent, matching
// observations following the initial half second of settling.
static inline double starfish_probe_sample(struct starfish_rate_probe *p,
                                           int64_t ns, double pts, double *measured)
{
    if (!p->active || ns == p->last_ns)
        return 0;
    if (p->last_ns && (ns < p->last_ns || ns - p->last_ns > 250000000))
        starfish_probe_interrupt(p);
    p->last_ns = ns;
    if (!p->start_ns) {
        p->start_ns = ns;
        p->start_pts = pts;
    }
    if (!p->logged && ns - p->start_ns >= 1000000000) {
        *measured = (pts - p->start_pts) * 1e9 / (ns - p->start_ns);
        p->logged = true;
    }
    if (ns - p->start_ns < 500000000)
        return 0;
    if (!p->base_ns) {
        p->base_ns = ns;
        p->base_pts = pts;
        return 0;
    }
    if (ns - p->base_ns < 1000000000)
        return 0;
    double rate = (pts - p->base_pts) * 1e9 / (ns - p->base_ns);
    p->base_ns = ns;
    p->base_pts = pts;
    double previous = p->previous;
    p->previous = rate;
    if (rate <= 0 || previous <= 0 || fabs(rate - previous) > 0.03 * previous)
        return 0;
    p->active = p->hold = false;
    bool wrong = fabs(rate - p->requested) > 0.05 * p->requested;
    bool was_wrong = fabs(previous - p->requested) > 0.05 * p->requested;
    if (wrong && was_wrong && p->requested != p->confirmed) {
        p->requested = p->confirmed;
        return p->confirmed;
    }
    if (!wrong && !was_wrong)
        p->confirmed = p->requested;
    return 0;
}
