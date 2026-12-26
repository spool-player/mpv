#pragma once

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
