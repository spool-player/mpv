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
    struct starfish_rates rates_queue = {0};
    starfish_schedule_rate(&rates_queue, 1, 3, 1100000000);
    for (int n = 0; n <= 4800; n += 240) {
        int64_t now = 1000000000 + n * 1000000000LL / 48000;
        double end = 0.100 + n * 3.0 / 48000;
        double playing = end - starfish_queued_time(&rates_queue, now, 0.100, 3);
        assert_true(fabs(playing - n / 48000.0) < 1e-9);
    }
    rates_queue = (struct starfish_rates){0};
    starfish_schedule_rate(&rates_queue, 3, 1, 1100000000);
    assert_true(fabs(starfish_queued_time(&rates_queue, 1050000000, 0.1, 1) - 0.2) < 1e-9);
    assert_true(fabs(starfish_queued_time(&rates_queue, 1100000000, 0.1, 1) - 0.1) < 1e-9);
    assert_true(fabs(starfish_queued_time(&rates_queue, 1000000000, 0.03, 1) - 0.09) < 1e-9);

    // A 200 ms queue spans four commands issued 50 ms apart, including
    // reversing direction before the first change reaches the device.
    struct starfish_rates q = {0};
    starfish_schedule_rate(&q, 1, 1.25, 1200000000);
    starfish_schedule_rate(&q, 1.25, 1.5, 1250000000);
    starfish_schedule_rate(&q, 1.5, 1.25, 1300000000);
    starfish_schedule_rate(&q, 1.25, 1, 1350000000);
    assert_true(fabs(starfish_queued_time(&q, 1150000000, 0.2, 1) - 0.25) < 1e-9);
    assert_false(starfish_advance_rate(&q, 1199999999));
    assert_true(q.playing == 1);
    assert_true(starfish_advance_rate(&q, 1200000000) && q.playing == 1.25);
    assert_true(starfish_advance_rate(&q, 1250000000) && q.playing == 1.5);
    assert_true(fabs(starfish_queued_time(&q, 1250000000, 0.1, 1) - 0.1375) < 1e-9);
    assert_true(starfish_advance_rate(&q, 1300000000) && q.playing == 1.25);
    assert_true(starfish_advance_rate(&q, 1350000000) && q.playing == 1);
    assert_false(q.count);

    for (int n = 0; n < 20; n++)
        starfish_schedule_rate(&q, 1, 1.25 + 0.05 * n, 1000 + n);
    assert_true(q.count == MP_ARRAY_SIZE(q.pending));
    assert_true(starfish_advance_rate(&q, 1000) && q.playing == 1.25);
    assert_true(q.pending[q.count - 1].at_ns == 1019);
    assert_true(fabs(q.pending[q.count - 1].speed - 2.2) < 1e-9);
}
