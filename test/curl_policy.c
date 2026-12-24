#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "stream/curl_policy.h"

#define MIB UINT64_C(1048576)
#define SECOND INT64_C(1000000000)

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

static struct mp_curl_window_input window(void)
{
    return (struct mp_curl_window_input) {
        .file_average_bps = 75000000,
        .capacity_bytes_per_second = 8000000,
        .playback_speed = 1,
        .rtt_ms = 300,
        .rtt_available = true,
        .consumer_draining = true,
        .receive_window_available = true,
        .receive_window_bytes = MIB,
        .manual_ceiling_available = true,
        .manual_ceiling_bytes = 32 * MIB,
        .autotune_ceiling_available = true,
        .autotune_ceiling_bytes = 8 * MIB * MP_CURL_RMEM_FACTOR,
        .range_bytes = MIB,
        .physical_connections = 1,
        .socket_budget_available = true,
        .available_socket_bytes = 64 * MIB,
    };
}

static void receive_window(void)
{
    struct mp_curl_window_input i = window();
    // A rate deficit by itself is not evidence of a receive ceiling.
    i.receive_window_available = false;
    assert(!mp_curl_window_candidate(&i).eligible);
    i.receive_window_available = true;
    i.capacity_bytes_per_second = 1000000;
    // The measured flight is only 300 kB despite the high declared rate.
    assert(!mp_curl_window_candidate(&i).eligible);
    i.capacity_bytes_per_second = 0;
    assert(!mp_curl_window_candidate(&i).eligible);
    i = window();
    struct mp_curl_policy_decision decision = mp_curl_window_candidate(&i);
    assert(decision.eligible && decision.requested_bytes == 9 * MIB);
    assert(decision.reserved_bytes == 9 * MIB * MP_CURL_RMEM_FACTOR && !decision.policy_limited);
    i.file_average_bps = 150000000;
    decision = mp_curl_window_candidate(&i);
    assert(decision.eligible && decision.requested_bytes == 16 * MIB && decision.policy_limited);
    i = window();
    i.physical_connections = 4;
    decision = mp_curl_window_candidate(&i);
    assert(decision.requested_bytes == 3 * MIB && decision.reserved_bytes == 12 * MIB * MP_CURL_RMEM_FACTOR);
    // A short range and a slow ramp cannot justify locking a socket to
    // less than its kernel's receive autotuning ceiling.
    i.manual_ceiling_bytes = 4 * MIB;
    i.autotune_ceiling_bytes = 32 * MIB;
    i.slow_connection_ramp = true;
    assert(mp_curl_window_candidate(&i).reason == MP_CURL_REASON_AUTOTUNE);
    i = window();
    i.manual_ceiling_bytes = 208 * 1024;
    assert(mp_curl_window_candidate(&i).reason == MP_CURL_REASON_RECEIVE_CLAMP);
    i = window();
    i.manual_ceiling_available = false;
    assert(mp_curl_window_candidate(&i).reason == MP_CURL_REASON_UNSUPPORTED);
    i = window();
    i.autotune_ceiling_bytes = 16 * MIB;
    i.range_bytes = 0;
    assert(mp_curl_window_candidate(&i).reason == MP_CURL_REASON_AUTOTUNE);
    i.range_bytes = 64 * MIB;
    assert(mp_curl_window_candidate(&i).reason == MP_CURL_REASON_AUTOTUNE);
    i.slow_connection_ramp = true;
    assert(mp_curl_window_candidate(&i).eligible == (MP_CURL_RMEM_FACTOR == 2));
    i = window();
    i.available_socket_bytes = 9 * MIB * MP_CURL_RMEM_FACTOR - 1;
    assert(mp_curl_window_candidate(&i).reason == MP_CURL_REASON_SOCKET_BUDGET);
    i = window();
    i.receive_window_bytes = 32 * MIB;
    assert(mp_curl_window_candidate(&i).reason == MP_CURL_REASON_AUTOTUNE);
    i.receive_window_bytes = 512 * 1024;
    assert(mp_curl_window_candidate(&i).eligible);
    i = window();
    i.windows = true;
    assert(!mp_curl_window_candidate(&i).eligible);
    i.slow_connection_ramp = true;
    assert(mp_curl_window_candidate(&i).eligible);
    i.rtt_ms = 99;
    assert(!mp_curl_window_candidate(&i).eligible);
    i = window();
    i.producer_backpressure = .05;
    assert(!mp_curl_window_candidate(&i).eligible);
    i = window();
    i.file_average_bps = 0;
    i.observed_peak_bps = 150000000;
    assert(!mp_curl_window_candidate(&i).eligible);
    i.observed_steady_bps = 75000000;
    assert(mp_curl_window_candidate(&i).eligible);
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
    h3_eligibility();
    receive_window();
    h3_adoption();
    puts("curl HTTP/3 and receive-window policy passed");
    return 0;
}
