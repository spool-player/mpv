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

// Subtitle packets of a Matroska file in the demuxer cache, for a track that is
// selected and for one that is not.

#include "libmpv_common.h"

static void sleep_ms(int ms)
{
    double end = mpv_get_time_us(ctx) + ms * 1000.0;
    while (mpv_get_time_us(ctx) < end) {
        mpv_event *event = mpv_wait_event(ctx, 0.005);
        if (event->event_id == MPV_EVENT_LOG_MESSAGE) {
            mpv_event_log_message *message = event->data;
            printf("[%s:%s] %s", message->prefix, message->level, message->text);
            if (strstr(message->text, "unjoinable"))
                fail("cached data was discarded\n");
        }
    }
}

static bool is_seeking(void)
{
    int seeking;
    get_property("seeking", MPV_FORMAT_FLAG, &seeking);
    return seeking;
}

static void seek_to(const char *seconds)
{
    const char *cmd[] = { "seek", seconds, "absolute+exact", NULL };
    command(cmd);
    for (int n = 0; n < 500; n++) {
        sleep_ms(10);
        if (!is_seeking()) {
            sleep_ms(200); // let the demuxer fill the cache
            return;
        }
    }
    fail("seek to %s did not finish\n", seconds);
}

static void play_to(double pts)
{
    set_property_string("pause", "no");
    for (int n = 0; n < 1000; n++) {
        double pos = 0;
        mpv_get_property(ctx, "time-pos", MPV_FORMAT_DOUBLE, &pos);
        if (pos >= pts) {
            set_property_string("pause", "yes");
            return;
        }
        sleep_ms(10);
    }
    fail("did not reach %f\n", pts);
}

static void expect_line(const char *expected)
{
    for (int n = 0; n < 300; n++) {
        char *text = mpv_get_property_string(ctx, "sub-text");
        bool found = text && strcmp(text, expected) == 0;
        mpv_free(text);
        if (found)
            return;
        sleep_ms(10);
    }
    fail("'%s' is not shown\n", expected);
}

int main(int argc, char **argv)
{
    if (argc != 2)
        return 1;

    ctx = mpv_create();
    if (!ctx)
        return 1;
    atexit(exit_cleanup);

    set_property_string("cache", "yes");
    set_property_string("cache-secs", "8");
    set_property_string("sid", "no");
    set_property_string("speed", "20");
    initialize();
    reload_file(argv[1]);

    // Turned on right after a seek, when little or nothing is cached yet.
    for (int n = 0; n < 5; n++) {
        const char *cmd[] = { "seek", "72.5", "absolute+exact", NULL };
        command(cmd);
        sleep_ms(4 * n);
        set_property_string("sid", "1");
        set_property_string("pause", "yes");
        expect_line("line 65");
        set_property_string("sid", "no");
        reload_file(argv[1]);
    }

    // Going back to a cached range resumes reading a bit before its end. The
    // packets read twice must not end up in the cache of the unselected tracks.
    play_to(20);
    seek_to("100");
    seek_to("20");
    play_to(30);
    seek_to("60");
    seek_to("45");
    play_to(62);

    // The first line after a cached range is a new one, and must be kept.
    reload_file(argv[1]);
    set_property_string("sid", "1");
    play_to(45);
    seek_to("110");
    seek_to("40");
    play_to(68);
    expect_line("line 65");
    return 0;
}
