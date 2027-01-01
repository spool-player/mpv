#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "curl_controller.h"

// Linux charges twice the SO_RCVBUF request for protocol overhead.
#if defined(__linux__)
#define MP_CURL_RMEM_FACTOR 2ULL
#else
#define MP_CURL_RMEM_FACTOR 1ULL
#endif

// Deadlines use the playback clock, which excludes user pauses.
int64_t mp_curl_read_deadline(int64_t now, double buffer_seconds, bool paused_for_cache);
int64_t mp_curl_seek_deadline(int64_t now, int64_t deadline, bool pending);

// Time until one more connection is tried after a refusal. `refused` says
// that the last such attempt was refused as well, `changed` that the server
// has served one more since, or that the line was lost.
int64_t mp_curl_probe_wait(int64_t wait, bool refused, bool changed);

// Estimate payload room only when TCP_INFO lacks the advertised window.
int64_t mp_curl_linux_window(int64_t advertised, int64_t buffer, int64_t scale,
                             int64_t cap, int64_t active_bytes);
// Whether a connection that has carried this much would have outgrown a window
// of this size if nothing limited it.
bool mp_curl_window_exercised(int64_t window, int64_t carried);
// Add one connection to the largest window seen on a path. One that has not
// used its window says nothing, however large it is.
int64_t mp_curl_path_window(int64_t largest, int64_t window, bool exercised);
enum mp_curl_linux_platform { MP_CURL_LINUX, MP_CURL_ANDROID, MP_CURL_WEBOS };
uint64_t mp_curl_linux_initial_window(int64_t autotune, uint64_t observed,
                                      enum mp_curl_linux_platform platform);

// All rates below are bits/s except explicitly named byte rates. CPU is a
// fraction of one worker core. No function opens sockets or changes policy.
struct mp_curl_policy_decision {
    bool eligible;
    int reason;
    uint64_t requested_bytes, reserved_bytes;
    double projected_cpu;
};
struct mp_curl_h3_input {
    int64_t now_ns, cooldown_until_ns;
    int cooldown_reason;
    bool prefer_h3, https, http3_supported, capability_evidence;
    bool rtt_available, out_of_order_growth, h2_head_of_line;
    bool counts_settled, ranges_settled;
    double rtt_ms, tcp_capacity_bytes_per_second, demand_bps;
    bool worker_cpu_available, tcp_cpu_available, constrained;
    double worker_cpu, tcp_cpu_ns_per_byte, cpu_penalty;
    bool hw_aes, quic_batching, udp_buffer_available;
    uint64_t udp_effective_bytes;
    double scheduling_lateness_p99_ms;
};
struct mp_curl_h3_watch {
    int64_t last_cpu_window_ns, last_observed_ns;
    uint64_t udp_drops;
    unsigned cpu_over_budget_windows;
    bool udp_drops_seen;
};
struct mp_curl_h3_window {
    int64_t end_ns;
    double worker_cpu;
    uint64_t udp_drops;
    bool worker_cpu_available, udp_drops_available;
};
struct mp_curl_h3_comparison {
    double tcp_before_bytes_per_second, tcp_after_bytes_per_second;
    double h3_bytes_per_second, tcp_cpu_ns_per_byte, h3_cpu_ns_per_byte, demand_bps;
    bool cpu_available, udp_drops_available, cache_pause;
    uint64_t udp_drops_before, udp_drops_after;
};

// Some systems refuse a receive buffer above their limit instead of lowering it.
// Halves `bytes` until `ask` accepts, never below `least`. 0: all refused.
int mp_curl_accepted_buffer(int bytes, int least, bool (*ask)(void *opaque, int bytes), void *opaque);
uint64_t mp_curl_udp_receive_bytes(double demand_bps, double scheduling_lateness_p99_ms);
bool mp_curl_use_multiple_tcp_connections(int requests, double rtt_ms, double demand_bps,
                                          uint64_t receive_window, bool h2_head_of_line);
bool mp_curl_slow_response_on_near_path(double rtt_ms, double ttfb_ms);
// Whether a response body of `bytes` that took `seconds` after its headers
// proves one connection cannot carry the target rate (allowing for slow start).
bool mp_curl_single_request_too_slow(uint64_t bytes, double seconds, double rtt_ms,
                                     double target_bytes_per_second);
struct mp_curl_policy_decision mp_curl_h3_eligible(const struct mp_curl_h3_input *input);
// Return a numeric revert reason, or NONE. Only independent completed 1-second
// CPU windows count; loss counters can trigger a revert immediately.
int mp_curl_h3_revert(struct mp_curl_h3_watch *watch, const struct mp_curl_h3_window *window);
bool mp_curl_h3_comparison_accepted(const struct mp_curl_h3_comparison *comparison, int *reason);
