#include "test_utils.h"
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
}
