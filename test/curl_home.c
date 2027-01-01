#include <assert.h>

#include "stream/curl_home.h"

#define HOME4(...) mp_curl_home_address(false, (const unsigned char[4]){__VA_ARGS__})
#define HOME6(...) mp_curl_home_address(true, (const unsigned char[16]){__VA_ARGS__})

int main(void)
{
    assert(HOME4(192, 168, 1, 2));
    assert(!HOME4(8, 8, 8, 8));
    assert(HOME6(0xfd, 1));
    assert(!HOME6(0x20, 0x01, 0x48, 0x60));

    // ::ffff:0:a.b.c.d, as a translator writes an IPv4 address
    assert(HOME6(0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 192, 168, 1, 2));
    assert(!HOME6(0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 8, 8, 8, 8));
    // 64:ff9b:1::a.b.c.d, a translator of this network only
    assert(HOME6(0, 0x64, 0xff, 0x9b, 0, 1, 0, 0, 0, 0, 0, 0, 10, 0, 0, 1));
    assert(!HOME6(0, 0x64, 0xff, 0x9b, 0, 1, 0, 0, 0, 0, 0, 0, 8, 8, 8, 8));
    return 0;
}
