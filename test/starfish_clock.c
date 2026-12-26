#include "test_utils.h"
#include "player/starfish_rate.h"
#include "video/out/starfish/starfish_clock.h"

int main(void)
{
    // getCurrentPlaytime holds each displayed PTS until the next frame.
    // Start and resume must lock even at the worst phase of a 24 Hz frame.
    const int rates[] = {250, 500, 750, 1000, 1250, 1500, 2000, 3000, 4000};
    for (size_t i = 0; i < MP_ARRAY_SIZE(rates); i++) {
        int rate = rates[i];
        int64_t ns = 0;
        while (ns < 1100000000 && !starfish_clock_window_complete(ns, rate))
            ns += 20000000;
        assert_true(ns <= 1000000000);
        double expected = rate / 1000.0;
        double frame = 1e9 / (24 * ns);
        assert_true(starfish_clock_rate_stable(expected - frame, rate));
        assert_true(starfish_clock_rate_stable(expected + frame, rate));
        assert_false(starfish_clock_rate_stable(0, rate));
        assert_false(starfish_clock_rate_stable(expected * 0.79, rate));
        assert_false(starfish_clock_rate_stable(expected * 1.21, rate));
    }
    assert_false(starfish_clock_window_complete(249999999, 1000));
    assert_true(starfish_clock_window_complete(250000000, 1000));
    assert_false(starfish_clock_rate_stable(1, 1500));
    assert_false(starfish_clock_rate_stable(1.5, 1000));

    // 4800 old-rate samples queued at 48 kHz. The 1 -> 3 step must not
    // invent a 200 ms phase error, even as new-rate audio fills the queue.
    struct starfish_rate_change rate = {.old_speed = 1, .until_ns = 1100000000};
    for (int n = 0; n <= 4800; n += 240) {
        int64_t now = 1000000000 + n * 1000000000LL / 48000;
        double end = 0.100 + n * 3.0 / 48000;
        double playing = end - starfish_queued_time(rate, now, 0.100, 3);
        assert_true(fabs(playing - n / 48000.0) < 1e-9);
    }
    rate.old_speed = 3;
    assert_true(fabs(starfish_queued_time(rate, 1050000000, 0.1, 1) - 0.2) < 1e-9);
    assert_true(fabs(starfish_queued_time(rate, 1100000000, 0.1, 1) - 0.1) < 1e-9);
    assert_true(fabs(starfish_queued_time(rate, 1000000000, 0.03, 1) - 0.09) < 1e-9);
}
