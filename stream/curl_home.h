/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <stdbool.h>
#include <string.h>

// Match Spool's HomeNetwork::localAddress, in network byte order.
static inline bool mp_curl_home_address(bool ipv6, const unsigned char *a)
{
    if (ipv6) {
        static const unsigned char mapped[12] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff,
        };
        static const unsigned char nat64[12] = {0, 0x64, 0xff, 0x9b};
        static const unsigned char local_nat64[6] = {0, 0x64, 0xff, 0x9b, 0, 1};
        static const unsigned char translated[12] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff,
        };
        static const unsigned char compatible[12] = {0};
        if (a[0] == 0x20 && a[1] == 0x02) // 6to4
            a += 2;
        else if (!memcmp(a, mapped, 12) || !memcmp(a, nat64, 12) ||
                 !memcmp(a, local_nat64, 6) || !memcmp(a, translated, 12) ||
                 !memcmp(a, compatible, 12))
            a += 12;
        else
            return (a[0] & 0xfe) == 0xfc || a[0] == 0xff ||
                   (a[0] == 0xfe && a[1] >= 0x80); // link and site local
    }
    return a[0] == 0 || a[0] == 10 || a[0] == 127 ||
           (a[0] == 100 && (a[1] & 0xc0) == 64) ||
           (a[0] == 169 && a[1] == 254) ||
           (a[0] == 172 && (a[1] & 0xf0) == 16) ||
           (a[0] == 192 && a[1] == 168) || (a[0] & 0xf0) == 224 ||
           !memcmp(a, "\xff\xff\xff\xff", 4);
}
