#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "stream/curl_policy.h"

#define MIB UINT64_C(1048576)
#define SECOND INT64_C(1000000000)

static int limit, asked;

static bool refuse_above_limit(void *opaque, int bytes)
{
    asked++;
    return bytes <= limit;
}

static void receive_buffer(void)
{
    int bytes[][3] = { // limit, accepted, asked: of 8 MiB, at least 1 MiB
        {8 << 20, 8 << 20, 1}, {7 << 20, 4 << 20, 2}, {3 << 20, 2 << 20, 3},
        {1 << 20, 1 << 20, 4}, {(1 << 20) - 1, 0, 4},
    };
    for (int n = 0; n < 5; n++) {
        limit = bytes[n][0];
        asked = 0;
        assert(mp_curl_accepted_buffer(8 << 20, 1 << 20, refuse_above_limit, NULL) == bytes[n][1]);
        assert(asked == bytes[n][2]);
    }
}

static struct mp_curl_h3_input remote(void)
{
    return (struct mp_curl_h3_input) {
        .now_ns = SECOND,
        .https = true,
        .http3_supported = true,
        .capability_evidence = true,
        .rtt_available = true,
        .rtt_ms = 150,
        .counts_settled = true,
        .ranges_settled = true,
        .tcp_capacity_bytes_per_second = 10000000,
        .demand_bps = 80000000,
        .worker_cpu_available = true,
        .tcp_cpu_available = true,
        .worker_cpu = .1,
        .tcp_cpu_ns_per_byte = 2,
        .hw_aes = true,
        .quic_batching = true,
        .udp_buffer_available = true,
        .udp_effective_bytes = 2 * MIB,
    };
}

static void h3_eligibility(void)
{
    struct mp_curl_h3_input i = remote();
    struct mp_curl_policy_decision decision = mp_curl_h3_eligible(&i);
    assert(decision.eligible && decision.projected_cpu > .05 && decision.projected_cpu < .1);
    i.rtt_ms = 1;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_H3_PATH);
    i.rtt_ms = 49.99;
    assert(!mp_curl_h3_eligible(&i).eligible);
    i.rtt_ms = 50;
    assert(mp_curl_h3_eligible(&i).eligible);
    i.counts_settled = false;
    assert(!mp_curl_h3_eligible(&i).eligible);
    i.out_of_order_growth = true;
    assert(mp_curl_h3_eligible(&i).eligible);
    i = remote();
    i.tcp_cpu_ns_per_byte = 20;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_H3_CPU);
    i = remote();
    i.worker_cpu = .5;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_H3_CPU);
    i = remote();
    i.worker_cpu_available = i.tcp_cpu_available = false;
    i.constrained = true;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_H3_CPU);
    i.constrained = false;
    assert(mp_curl_h3_eligible(&i).eligible);
    i = remote();
    i.tcp_cpu_ns_per_byte = NAN;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_H3_CPU);
    i = remote();
    i.hw_aes = false;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_AES);
    i = remote();
    i.udp_effective_bytes = 400000; // 25 ms requires 437500 bytes on this path.
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_H3_BUFFER);
    i.udp_effective_bytes = 437500;
    assert(mp_curl_h3_eligible(&i).eligible);
    i.quic_batching = false;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_BATCHING);
    i = remote();
    i.cooldown_until_ns = 600 * SECOND;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_H3_FAILED);
    i.now_ns = i.cooldown_until_ns;
    assert(mp_curl_h3_eligible(&i).eligible);
    // Explicit preference skips path/CPU/crypto, but never the receive budget,
    // verified batching, unsupported build or failed-origin cooldown.
    i = remote();
    i.prefer_h3 = true;
    i.rtt_ms = 1;
    i.hw_aes = false;
    i.worker_cpu = 1;
    i.capability_evidence = false;
    assert(mp_curl_h3_eligible(&i).eligible);
    i.udp_buffer_available = false;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_H3_BUFFER);
    i.udp_buffer_available = true;
    i.http3_supported = false;
    assert(mp_curl_h3_eligible(&i).reason == MP_CURL_REASON_UNSUPPORTED);
    assert(mp_curl_udp_receive_bytes(0, 0) == 256 * 1024);
    assert(mp_curl_udp_receive_bytes(80000000, 10) == MIB);
    assert(mp_curl_udp_receive_bytes(80000000, 100) == 4 * MIB);
    assert(mp_curl_udp_receive_bytes(1000000000, 1000) == 8 * MIB);
}

static void h3_adoption(void)
{
    struct mp_curl_h3_watch watch = { 0 };
    struct mp_curl_h3_window w = {
        .end_ns = SECOND, .worker_cpu = .4, .worker_cpu_available = true, .udp_drops_available = true, .udp_drops = 10
    };
    assert(mp_curl_h3_revert(&watch, &w) == MP_CURL_REASON_NONE);
    w.end_ns += SECOND / 4;
    assert(mp_curl_h3_revert(&watch, &w) == MP_CURL_REASON_NONE);
    w.end_ns = 2 * SECOND;
    assert(mp_curl_h3_revert(&watch, &w) == MP_CURL_REASON_H3_CPU);
    watch = (struct mp_curl_h3_watch) { 0 };
    w.end_ns = SECOND;
    w.worker_cpu = .2;
    assert(mp_curl_h3_revert(&watch, &w) == MP_CURL_REASON_NONE);
    w.end_ns += SECOND / 4;
    w.udp_drops++;
    assert(mp_curl_h3_revert(&watch, &w) == MP_CURL_REASON_H3_DROPS);
    struct mp_curl_h3_comparison c = { .tcp_before_bytes_per_second = 10000000,
        .tcp_after_bytes_per_second = 11000000,
        .h3_bytes_per_second = 14000000,
        .tcp_cpu_ns_per_byte = 1,
        .h3_cpu_ns_per_byte = 1.7,
        .demand_bps = 80000000,
        .cpu_available = true,
        .udp_drops_available = true };
    int reason;
    assert(mp_curl_h3_comparison_accepted(&c, &reason));
    c.udp_drops_after = 1;
    assert(!mp_curl_h3_comparison_accepted(&c, &reason) && reason == MP_CURL_REASON_H3_DROPS);
    c.udp_drops_after = 0;
    c.h3_cpu_ns_per_byte = 40;
    assert(!mp_curl_h3_comparison_accepted(&c, &reason) && reason == MP_CURL_REASON_H3_CPU);
    c.h3_cpu_ns_per_byte = 3;
    assert(mp_curl_h3_comparison_accepted(&c, &reason)); // absolute CPU remains below 30%.
    c.cache_pause = true;
    assert(!mp_curl_h3_comparison_accepted(&c, &reason) && reason == MP_CURL_REASON_DEADLINE);
    c.cache_pause = false;
    c.tcp_after_bytes_per_second = 15000000;
    assert(!mp_curl_h3_comparison_accepted(&c, &reason) && reason == MP_CURL_REASON_INCONCLUSIVE);
}

int main(void)
{
    // Before Linux 6.2, the live receive window is absent from TCP_INFO.
    // A real measurement, including zero, always wins over an estimate.
    assert(mp_curl_linux_window(70000, 100000, 1, 60000, 200000) == 70000);
    assert(mp_curl_linux_window(0, 100000, 1, 60000, 200000) == 0);
    assert(mp_curl_linux_window(-1, 100000, 1, 60000, 200000) == 50000);
    assert(mp_curl_linux_window(-1, 100000, 2, 60000, 200000) == 60000);
    assert(mp_curl_linux_window(-1, 100000, -2, -1, 200000) == 25000);
    assert(mp_curl_linux_window(-1, 100000, 0, -1, 200000) == 100000);
    assert(mp_curl_linux_window(-1, 100000, INT64_MIN, 60000, 200000) == 60000);
    assert(mp_curl_linux_window(-1, -1, 1, -1, 200000) == -1);

    // A new or idle spare must not make a healthy line look limited.
    assert(mp_curl_linux_window(-1, 131072, 1, 64000, 0) == -1);
    assert(mp_curl_linux_window(-1, 131072, 1, 64000, 12000) == -1);
    assert(mp_curl_linux_window(-1, 131072, 1, 64000, 64000) == 64000);
    assert(mp_curl_linux_window(93000, 131072, 1, 64000, 0) == 93000);
    assert(mp_curl_linux_initial_window(-1, 0, MP_CURL_ANDROID) == MIB);
    assert(mp_curl_linux_initial_window(-1, 2 * MIB, MP_CURL_ANDROID) == 2 * MIB);
    assert(mp_curl_linux_initial_window(6 * MIB, 0, MP_CURL_ANDROID) == 3 * MIB);
    assert(mp_curl_linux_initial_window(-1, 0, MP_CURL_LINUX) == 256 * 1024);
    assert(mp_curl_linux_initial_window(-1, 0, MP_CURL_WEBOS) == 3 * MIB);
    assert(mp_curl_linux_initial_window(2 * MIB, 0, MP_CURL_WEBOS) == MIB);
    assert(mp_curl_linux_initial_window(-1, 128 * 1024, MP_CURL_WEBOS) == 128 * 1024);
    assert(mp_curl_linux_initial_window(-1, 4 * MIB, MP_CURL_WEBOS) == 4 * MIB);

    // A blocked read-ahead thread need not mean playback has stalled.
    assert(mp_curl_read_deadline(SECOND, 90, false) == 0);
    assert(mp_curl_read_deadline(SECOND, .25, false) == 16 * SECOND);
    assert(mp_curl_read_deadline(SECOND, 1, false) == 16 * SECOND);
    assert(mp_curl_read_deadline(SECOND, 2, false) == 0);
    assert(mp_curl_read_deadline(SECOND, 2, true) == 16 * SECOND);
    assert(mp_curl_seek_deadline(SECOND, 2 * SECOND, true) == 2 * SECOND);
    assert(mp_curl_seek_deadline(SECOND, 2 * SECOND, false) == 0);
    assert(mp_curl_seek_deadline(SECOND, SECOND, true) == 0);
    assert(mp_curl_seek_deadline(SECOND, SECOND - 1, true) == 0);
    // An idle connection with a large window does not lift a tested small one.
    assert(mp_curl_path_window(0, 2 << 20, false) == 0);
    assert(mp_curl_path_window(mp_curl_path_window(0, 256 << 10, true), 2 << 20, false) == 256 << 10);
    assert(mp_curl_path_window(mp_curl_path_window(0, 2 << 20, false), 256 << 10, true) == 256 << 10);
    assert(mp_curl_path_window(256 << 10, 2 << 20, true) == 2 << 20);
    // A refusing server hears from us less and less often.
    int64_t wait = 0;
    const int waits[] = {60, 120, 240, 480, 600, 600};
    for (int n = 0; n < 6; n++) {
        wait = mp_curl_probe_wait(wait, n > 0, false);
        assert(wait == waits[n] * SECOND);
        // An attempt that nothing made use of proves neither.
        assert(mp_curl_probe_wait(wait, false, false) == wait);
    }
    assert(mp_curl_probe_wait(wait, false, true) == 60 * SECOND);
    assert(mp_curl_probe_wait(wait, true, true) == 60 * SECOND);

    // A near HTTPS origin can take 226 ms to answer without being TCP-bound.
    assert(mp_curl_slow_response_on_near_path(1, 226));
    assert(!mp_curl_use_multiple_tcp_connections(4, 1, 65000000, 256 << 10, false));
    assert(!mp_curl_slow_response_on_near_path(300, 300));
    assert(mp_curl_use_multiple_tcp_connections(4, 300, 65000000, 256 << 10, false));
    // A shared HTTP/2 connection that measurably misses demand escapes on any path.
    assert(mp_curl_use_multiple_tcp_connections(4, 1, 65000000, 256 << 10, true));
    // On older kernels the advertised window is unknown. A measured H2
    // shortfall is sufficient to split even in the 35–50 ms interval.
    assert(!mp_curl_use_multiple_tcp_connections(4, 40, 65000000, 0, false));
    assert(mp_curl_use_multiple_tcp_connections(4, 40, 65000000, 0, true));
    assert(!mp_curl_use_multiple_tcp_connections(1, 1, 65000000, 256 << 10, true));
    // What a new or a growing connection advertises says nothing of its limit.
    assert(!mp_curl_window_exercised(64 << 10, 0));
    assert(!mp_curl_window_exercised(64 << 10, 200 << 10));
    assert(!mp_curl_window_exercised(300 << 10, 400 << 10));
    assert(!mp_curl_window_exercised(-1, 64 << 20));
    assert(mp_curl_window_exercised(64 << 10, 256 << 10));

    // 65 Mbit/s needs 14.2 MB/s from one connection. A 256 KiB prefix over
    // an 8 ms Wi-Fi LAN spends ~5 round trips in slow start (~40 ms), which is
    // not evidence of a slow connection; 70 ms or a throttled 5 MB/s is.
    double target = 1.75 * 65000000 / 8;
    assert(!mp_curl_single_request_too_slow(256 << 10, .040, 8, target));
    assert(!mp_curl_single_request_too_slow(256 << 10, .010, 1, target));
    assert(mp_curl_single_request_too_slow(256 << 10, .070, 8, target));
    assert(mp_curl_single_request_too_slow(256 << 10, (256 << 10) / 5e6, 1, target));
    // A local proxy hiding a 140 ms window-capped path: the TCP hop is near.
    assert(mp_curl_single_request_too_slow(256 << 10, .700, .05, target));
    assert(!mp_curl_single_request_too_slow(0, 1, 1, target));
    receive_buffer();
    h3_eligibility();
    h3_adoption();
    puts("curl HTTP/3 and TCP policy passed");
    return 0;
}
