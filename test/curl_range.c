#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "stream/curl_range.h"

#define MIB (UINT64_C(1) << 20)

int main(void)
{
    // The same 64 MiB moves from the network to the packet cache. Only
    // the leading read can progress when the cache is completely full.
    assert(mp_curl_range_room(64 * MIB, 0, false) == 64 * MIB);
    assert(!mp_curl_range_room(64 * MIB, 64 * MIB, false));
    assert(!mp_curl_range_room(48 * MIB, 48 * MIB, false));
    assert(!mp_curl_range_room(8 * MIB, 9 * MIB, false));
    assert(mp_curl_range_room(0, 0, true) == MP_CURL_BLOCK_SIZE);
    assert(!mp_curl_range_room(0, 0, false));

    static uint8_t data[3 * MP_CURL_BLOCK_SIZE + 17], out[sizeof(data)];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = i * 17 + i / 123;
    struct mp_curl_range buf = {0};
    assert(mp_curl_range_init(&buf, sizeof(data)));
    size_t cut = MP_CURL_BLOCK_SIZE + 31;
    assert(mp_curl_range_write(&buf, 0, data, cut, 0));
    // Retry overlaps a block boundary. A mismatch must leave the original intact.
    data[cut - 1] ^= 1;
    assert(!mp_curl_range_write(&buf, 0, data, sizeof(data), cut));
    data[cut - 1] ^= 1;
    assert(mp_curl_range_write(&buf, 0, data, sizeof(data), cut));
    mp_curl_range_read(&buf, 0, out, cut);
    assert(mp_curl_range_release(&buf, cut) == MP_CURL_BLOCK_SIZE);
    assert(!mp_curl_range_release(&buf, cut));
    mp_curl_range_read(&buf, cut, out + cut, sizeof(data) - cut);
    assert(!memcmp(data, out, sizeof(data)));
    assert(mp_curl_range_release(&buf, sizeof(data)) == sizeof(data) - MP_CURL_BLOCK_SIZE);
    assert(!buf.blocks);

    // Cancel with a partially filled block and unopened later blocks.
    assert(mp_curl_range_init(&buf, sizeof(data)));
    assert(mp_curl_range_write(&buf, 0, data, 3, 0));
    assert(mp_curl_range_release(&buf, sizeof(data)) == sizeof(data));
    assert(!buf.blocks);
    return 0;
}
