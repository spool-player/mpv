#pragma once

#include <stdint.h>
#include <string.h>

#include "common/common.h"

// Keep just the last device buffer of PCM, before a push driver packs the
// samples in place. On a device without pause, a reset discards the unplayed
// tail. Restore only that tail before reading any new samples.
struct pcm_history {
    uint8_t *data;
    int capacity, planes, stride;
    int next, used, pending;
};

static inline void pcm_history_store(struct pcm_history *h, void **src, int count)
{
    int first = MPMIN(count, h->capacity - h->next);
    for (int n = 0; n < h->planes; n++) {
        uint8_t *base = h->data + (size_t)n * h->capacity * h->stride;
        memcpy(base + h->next * h->stride, src[n], first * h->stride);
        memcpy(base, (uint8_t *)src[n] + first * h->stride, (count - first) * h->stride);
    }
    h->next = (h->next + count) % h->capacity;
    h->used = MPMIN(h->used + count, h->capacity);
}

static inline void pcm_history_hold(struct pcm_history *h, int queued)
{
    // Another pause may interrupt a partial restore.
    h->pending = MPMIN(h->used, h->pending + MPMAX(0, queued));
}

static inline int pcm_history_restore(struct pcm_history *h, void **dst, int space)
{
    int count = MPMIN(space, h->pending);
    int pos = (h->next + h->capacity - h->pending) % h->capacity;
    int first = MPMIN(count, h->capacity - pos);
    for (int n = 0; n < h->planes; n++) {
        uint8_t *base = h->data + (size_t)n * h->capacity * h->stride;
        memcpy(dst[n], base + pos * h->stride, first * h->stride);
        memcpy((uint8_t *)dst[n] + first * h->stride, base, (count - first) * h->stride);
    }
    h->pending -= count;
    return count;
}
