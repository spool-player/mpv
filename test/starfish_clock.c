#include "test_utils.h"
#include "player/starfish_cache.h"
#include "player/starfish_rate.h"
#include "video/out/starfish/starfish_clock.h"

// Use the frame-change anchor as the VO does. Hold a coarse 25 fps frame
// between polls, including at 0.25x when a frame lasts 160 ms.
static int measure_rate(struct starfish_rate_probe *p, double requested,
                        double actual, int lag_ms, int stall_ms)
{
    starfish_probe_begin(p, requested);
    int changes = 0;
    int last_frame = -1;
    double measured = 0;
    for (int ms = 0; ms <= 6000; ms += 20) {
        int active = MPMAX(ms - stall_ms, 0);
        double pos = MPMIN(active, lag_ms) + MPMAX(0, active - lag_ms) * actual;
        int frame = (int)(pos / 40);
        if (frame == last_frame)
            continue;
        last_frame = frame;
        double fallback = starfish_probe_sample(p, (ms + 1000) * 1000000LL,
                                                frame * 0.04, &measured);
        if (fallback) {
            assert_true(ms >= 2500 && fallback == p->confirmed);
            changes++;
        }
    }
    assert_true(measured > 0);
    return changes;
}

static void test_rate_probe(void)
{
    struct starfish_rate_probe p = {0};
    // 4% drift can pass the two windows but exceed the resampler's range.
    assert_true(measure_rate(&p, 1.25, 1.2, 0, 0) == 0);
    assert_false(starfish_probe_realign(&p, 1));
    starfish_probe_interrupt(&p);
    assert_false(starfish_probe_realign(&p, 1));
    assert_false(starfish_probe_realign(&p, -1));
    assert_false(starfish_probe_realign(&p, 1));
    assert_true(starfish_probe_realign(&p, 1) == 1);
    assert_false(starfish_probe_realign(&p, 1));

    assert_true(measure_rate(&p, 1.25, 1, 0, 0) == 1);
    assert_true(measure_rate(&p, 1.5, 1, 0, 0) == 1);
    assert_true(measure_rate(&p, 1.5, 1.2, 0, 0) == 1);
    assert_true(measure_rate(&p, 1.5, 1.5, 200, 0) == 0);
    assert_true(measure_rate(&p, 1.5, 1.5, 500, 0) == 0);
    assert_true(measure_rate(&p, 1.5, 1.5, 0, 300) == 0);
    for (int i = 1; i <= 16; i++) {
        double rate = i * 0.25;
        assert_true(measure_rate(&p, rate, rate, 0, 0) == 0);
    }
    assert_true(p.confirmed == 4);
    assert_true(measure_rate(&p, 1.5, 1.2, 0, 0) == 1);
    assert_true(p.requested == 4);

    // An interruption must invalidate the first window and release hard sync.
    starfish_probe_begin(&p, 1.5);
    double measured = 0;
    for (int i = 0; i <= 15; i++)
        starfish_probe_sample(&p, 1000000000LL + i * 100000000LL, i * 0.1, &measured);
    assert_true(p.previous > 0 && p.hold);
    starfish_probe_interrupt(&p);
    assert_false(p.hold);
    for (int i = 0; i <= 15; i++)
        assert_false(starfish_probe_sample(&p, 3000000000LL + i * 100000000LL,
                                           60 + i * 0.1, &measured));
    assert_true(p.active);
}

static void test_cache(void)
{
    assert_true(fabs(starfish_reserve(0, 13.6, 12) - 1.6) < 0.001);
    assert_true(starfish_reserve(1, MP_NOPTS_VALUE, 12) == 1);
    assert_true(starfish_reserve(0, 11, 12) == 0);
    assert_false(starfish_audio_ready(false, 14, 12));
    assert_false(starfish_audio_ready(true, 12, 12));
    assert_true(starfish_audio_ready(true, 12.04, 12));
    // L4: 97 ms is the configured route delay. Keep it in the audio
    // timeline and compensate only for waiting on the picture transition.
    double start = starfish_audio_prime_pts(15.307, 0.097, 24000.0 / 1001);
    assert_true(fabs(start + 0.097 - 15.349) < 0.002);
    assert_true(fabs(starfish_audio_prime_pts(1, -0.02, 25) - 1.059) < 0.0001);
    assert_true(starfish_audio_prime_pts(1, 0, 0) == 1);
    assert_true(starfish_refill(1, 1, 1) == 1);
    assert_true(starfish_refill(4, 1, 1.19) == 4);
    assert_true(starfish_refill(4, 1, 1.2) == 1);
    assert_true(fabs(starfish_refill(1, 1, 1.0 / 3) - 20.0 / 3) < 0.001);
    assert_true(starfish_refill(1, 1, 0) == 10);
    assert_true(starfish_refill(1, 1.5, 0.5) == 10);
    struct starfish_delivery d = {0};
    starfish_sample(&d, 0, 0.5, 1, 0, 0, 8000);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 1);
    d.nearby = true;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 0.5);
    assert_true(starfish_wait_seconds(&d, 1, 2, SF_PREROLL_PLAY) == 1);
    assert_true(starfish_wait_seconds(&d, 0.2, 1, SF_PREROLL_PLAY) == 0.2);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_OFF) == 1);
    starfish_sample(&d, 0.5, 0.5, 1, 0, 0, 8000);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 10);
    // An immediate first look after a seek, then R4a's release window.
    // Measure the reserve from the stationary seek target in both cases.
    d = (struct starfish_delivery){0};
    starfish_sample(&d, 0, 1.4, 1, 0, 1289, 8000);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_SEEK) == 2);
    starfish_sample(&d, 1, 2.366, 1, 450, 1749, 8000);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_SEEK) == 2);
    // Recorded opening decisions. A second of film blocked behind the
    // front is enough to make one window's burst suspect on M2.
    d.nearby = false;
    d.reordered = 1.3;
    d.received_rate = 1.73;
    d.rate = 1.23;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) > 1.501); // M2
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_OFF) == 1);
    d.rate = 2.13;
    d.received_rate = 1.90;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) <= 1.335); // L1
    d.rate = 1.09;
    d.received_rate = 0.62;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) <= 2.502); // L2
    d.rate = 0.84;
    d.received_rate = 0.52;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) <= 2.336); // M1
    d.rate = 0.5;
    d.received_rate = 0.5;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 5);
    d.reordered = 0;
    d.rate = 1.23;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 1);
    // A fast window after a distant seek can be followed by a second stop.
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_SEEK) == 2);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_OFF) == 1);
    d.nearby = true;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_SEEK) == 1);
    d.rate = -1;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_SEEK) == 0.5);
    d.nearby = false;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_SEEK) == 2);
    assert_true(starfish_wait_seconds(&d, 1, 1.5, SF_PREROLL_SEEK) == 3);
    assert_true(starfish_wait_seconds(&d, 0, 1, SF_PREROLL_SEEK) == 0);
    d.rate = 0.5;
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_SEEK) == 5);
    // A burst unlocks two seconds of old data but the line has stopped.
    // A trickle then resumes while the next gap grows. Only real forward
    // progress can use the received rate, and never to reduce a replay.
    d = (struct starfish_delivery){0};
    starfish_sample(&d, 0, 0, 1, 0, 3500, 8000);
    starfish_sample(&d, 1, 1.5, 1, 2000, 1500, 8000);
    assert_true(d.rate == 2 && d.received_rate == 0);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 2);
    starfish_sample(&d, 2, 1.5, 1, 2000, 2600, 8000);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 10);
    starfish_sample(&d, 3, 2, 1, 2100, 3500, 8000);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 2);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_OFF) == 9);
    starfish_sample(&d, 4, 2.1, 1, 2200, 3900, 8000);
    assert_true(starfish_wait_seconds(&d, 1, 1, SF_PREROLL_PLAY) == 5);
    d = (struct starfish_delivery){0};
    for (int i = 0; i <= 40; i++)
        starfish_sample(&d, i * 0.25, 0, 1, 0, 0, 8000);
    assert_true(d.rate == 0);
    // A full second at 120% after a long gap is sufficient. Do not
    // include another half-second of the preceding outage in that rate.
    for (int i = 1; i <= 4; i++)
        starfish_sample(&d, 10 + i * 0.25, 0.5, 1, i * 300, 0, 8000);
    assert_true(starfish_refill(4, 1, d.rate) == 1);
    starfish_sample(&d, 12, 1, 2, 0, 0, 0);
    assert_true(d.rate < 0);
    starfish_sample(&d, 13, 1.5, 2, 0, 0, 0);
    assert_true(d.rate == 0.5);
    starfish_sample(&d, 16, 2, 2, 0, 0, 0);
    assert_true(d.rate < 0);
    // Preroll, user pause, seek and idle/EOF can't initiate a hold.
    assert_true(starfish_cache_action(false, false, false, false, false, 0, 1, 1) == SF_RUN);
    assert_true(starfish_cache_action(false, true, true, false, false, 0, 1, 1) == SF_RUN);
    assert_true(starfish_cache_action(false, true, false, true, false, 0, 4, 1) == SF_RUN);
    assert_true(starfish_cache_action(false, true, false, false, true, 0, 1, 1) == SF_RUN);
    assert_true(starfish_cache_action(false, true, false, false, false, 0.3, 4, 1) == SF_RUN);
    assert_true(starfish_cache_action(false, true, false, false, false, 0.05, 1, 1) == SF_CHECK_OUTPUT);
    assert_true(starfish_cache_action(true, true, false, false, false, 0.05, 1, 1) == SF_REFILL);
    assert_true(starfish_cache_action(true, true, false, false, false, 1, 1, 1) == SF_RUN);
    assert_true(starfish_cache_action(true, true, false, false, false, 1, 4, 1) == SF_REFILL);
    assert_true(starfish_cache_action(true, true, false, false, false, 4, 4, 1) == SF_RUN);
    assert_true(starfish_cache_action(true, true, false, true, false, 1, 4, 1) == SF_RUN);
    assert_true(starfish_cache_action(true, true, false, false, true, 1, 4, 1) == SF_RUN);
}


int main(void)
{
    test_cache();
    test_rate_probe();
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
