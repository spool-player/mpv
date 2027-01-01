#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "curl_range.h"

uint64_t mp_curl_range_room(uint64_t space, uint64_t queued, bool leading)
{
    // A packet crossing the cache limit must be able to finish.
    if (leading && space < MP_CURL_BLOCK_SIZE)
        space = MP_CURL_BLOCK_SIZE;
    return space > queued ? space - queued : 0;
}

bool mp_curl_range_init(struct mp_curl_range *buf, size_t size)
{
    assert(!buf->blocks && size);
    size_t count = 1 + (size - 1) / MP_CURL_BLOCK_SIZE;
    uint8_t **blocks = calloc(count, sizeof(*blocks));
    if (!blocks)
        return false;
    *buf = (struct mp_curl_range){.size = size, .blocks = blocks};
    return true;
}

static size_t block_size(size_t remaining)
{
    return remaining < MP_CURL_BLOCK_SIZE ? remaining : MP_CURL_BLOCK_SIZE;
}

bool mp_curl_range_write(struct mp_curl_range *buf, size_t pos, const void *src,
                         size_t len, size_t overlap)
{
    assert(pos <= buf->size && len <= buf->size - pos);
    if (pos < buf->released)
        return false;
    const uint8_t *data = src;
    while (len) {
        size_t offset = pos % MP_CURL_BLOCK_SIZE;
        size_t n = MP_CURL_BLOCK_SIZE - offset;
        if (n > len)
            n = len;
        uint8_t **block = &buf->blocks[pos / MP_CURL_BLOCK_SIZE];
        if (!*block) {
            assert(!offset && !overlap);
            *block = malloc(block_size(buf->size - pos));
            if (!*block)
                return false;
        }
        size_t check = overlap < n ? overlap : n;
        if (check && memcmp(*block + offset, data, check))
            return false;
        memcpy(*block + offset + check, data + check, n - check);
        overlap -= check;
        data += n;
        pos += n;
        len -= n;
    }
    return true;
}

void mp_curl_range_read(const struct mp_curl_range *buf, size_t pos, void *dst, size_t len)
{
    assert(pos <= buf->size && len <= buf->size - pos);
    uint8_t *data = dst;
    while (len) {
        size_t offset = pos % MP_CURL_BLOCK_SIZE;
        size_t n = MP_CURL_BLOCK_SIZE - offset;
        if (n > len)
            n = len;
        memcpy(data, buf->blocks[pos / MP_CURL_BLOCK_SIZE] + offset, n);
        data += n;
        pos += n;
        len -= n;
    }
}

// Return the charge only when the backing storage is actually gone.
size_t mp_curl_range_release(struct mp_curl_range *buf, size_t consumed)
{
    assert(consumed <= buf->size);
    size_t before = buf->released;
    while (buf->released < consumed) {
        size_t n = block_size(buf->size - buf->released);
        if (n > consumed - buf->released)
            break;
        free(buf->blocks[buf->released / MP_CURL_BLOCK_SIZE]);
        buf->released += n;
    }
    size_t freed = buf->released - before;
    if (buf->released == buf->size) {
        free(buf->blocks);
        *buf = (struct mp_curl_range){0};
    }
    return freed;
}
