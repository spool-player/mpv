#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The curl thread owns the block table. The reader may copy published bytes
// without the lock until it advances the consumed cursor.
#define MP_CURL_BLOCK_SIZE (64 * 1024)

struct mp_curl_range {
    uint8_t **blocks;
    size_t size, released;
};

uint64_t mp_curl_range_room(uint64_t space, uint64_t queued, bool leading);
bool mp_curl_range_init(struct mp_curl_range *buf, size_t size);
bool mp_curl_range_write(struct mp_curl_range *buf, size_t pos, const void *src,
                         size_t len, size_t overlap);
void mp_curl_range_read(const struct mp_curl_range *buf, size_t pos, void *dst, size_t len);
size_t mp_curl_range_release(struct mp_curl_range *buf, size_t consumed);
