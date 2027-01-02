#pragma once

#include <stdbool.h>
#include <stdint.h>

#define MP_CURL_MAX_LANES 32

// Pure transport policy. Curl, clocks, admission and publication stay with the
// worker. A decision describes bytes the worker must reserve before applying it.
enum mp_curl_controller_state {
    MP_CURL_OBSERVE,
    MP_CURL_BASELINE_BEFORE,
    MP_CURL_CANDIDATE,
    MP_CURL_BASELINE_AFTER,
    MP_CURL_RETIRING,
    MP_CURL_PAUSED,
};
enum mp_curl_controller_action {
    MP_CURL_HOLD,
    MP_CURL_START_PHASE,
    MP_CURL_RESTORE,
    MP_CURL_DEFER,
    MP_CURL_CANCEL_SUFFIX,
};
enum mp_curl_reason {
    MP_CURL_REASON_NONE = 0,
    MP_CURL_REASON_STARTUP = 1,
    MP_CURL_REASON_DEMAND = 2,
    MP_CURL_REASON_HOL = 3,
    MP_CURL_REASON_CPU = 4,
    MP_CURL_REASON_EXPLORE = 5,
    MP_CURL_REASON_PROTOCOL = 7,
    MP_CURL_REASON_RANGE = 8,
    MP_CURL_REASON_MEMORY = 9,
    MP_CURL_REASON_EPOCH = 10,
    MP_CURL_REASON_HEADROOM = 11,
    MP_CURL_REASON_INVALID = 12,
    MP_CURL_REASON_ACCEPTED = 13,
    MP_CURL_REASON_REJECTED = 14,
    MP_CURL_REASON_INCONCLUSIVE = 15,
    MP_CURL_REASON_POOL = 16,
    MP_CURL_REASON_DEADLINE = 17,
    MP_CURL_REASON_FIXED = 18,
    MP_CURL_REASON_OFF = 19,
    MP_CURL_REASON_UNSUPPORTED = 20,
    MP_CURL_REASON_REPRESENTATION = 21,
    MP_CURL_REASON_VALIDATOR = 22,
    MP_CURL_REASON_DESCRIPTORS = 23,
    MP_CURL_REASON_BATCH = 24,
    MP_CURL_REASON_RAW_MEMORY = 26,
    MP_CURL_REASON_FOREIGN = 27,
    MP_CURL_REASON_H3_PATH = 28,
    MP_CURL_REASON_H3_CPU = 29,
    MP_CURL_REASON_H3_BUFFER = 30,
    MP_CURL_REASON_H3_DROPS = 31,
    MP_CURL_REASON_AES = 32,
    MP_CURL_REASON_BATCHING = 33,
    MP_CURL_REASON_FLOW_CONTROL = 36,
    MP_CURL_REASON_H3_FAILED = 37,
    MP_CURL_REASON_H2_FAILED = 38,
};
struct mp_curl_profile {
    int requests, connections, http_mode, http_version;
    uint64_t range_bytes, udp_receive_bytes;
};
struct mp_curl_count_evidence {
    double capacity, demand_bps;
    int64_t sampled_ns, rejected_ns, updated_ms;
    double rejected_capacity;
    unsigned samples, playback_samples;
    int source;
    struct mp_curl_profile profile;
};
// What the last complete comparison of two request counts measured.
struct mp_curl_trial {
    int64_t ended_ns; // 0: none yet
    int connections, trial_connections;
    double before, during, after; // bytes/s
};
struct mp_curl_controller {
    struct mp_curl_count_evidence counts[MP_CURL_MAX_LANES];
    struct mp_curl_trial last_trial;
    int state, reason, baseline, candidate, action, target_requests;
    int64_t epoch, profile_generation, last_trial_ns, started_ns, last_now_ns;
    int64_t stable_since_ns, negative_since_ns, deficit_since_ns, last_decision_ns;
    int64_t prefix_progress_ns, last_buffer_ns, refill_since_ns, refill_ns;
    int64_t completion_deadline_ns, safety_deadline_ns, trial_duration_ns;
    uint64_t last_ordered_bytes, phase_start, phase_end, trial_range_bytes;
    uint64_t batch_bytes, required_raw_bytes;
    int required_descriptors;
    double baseline_capacity, candidate_capacity, urgency, runway_seconds;
    double buffer_slope, last_buffer_seconds, trial_buffer_seconds;
    double previous_capacity, phase_buffer_seconds, trial_demand;
    double baseline_cost, candidate_cost;
    // A measured deficit invalidates smaller counts on this stream.
    int refill_floor;
    int64_t lane_second;
    double lane_rate[10];
    // The count and rate before the last refills, until they are judged.
    int step_from, step_floor, step_samples, line_requests;
    int64_t step_ns, step_second;
    double step_rate, step_sum;
    double line_rate; // more requests did not raise this; 0: unknown
    int preferred;
    double preferred_demand;
    bool buffer_seen, experiment, consuming, recovery_adoption, trial_clock, baseline_comparable;
    struct mp_curl_profile active_profile, candidate_profile;
};
struct mp_curl_observation {
    int64_t now_ns, wall_ms, epoch, profile_generation;
    int requests, max_requests, fixed_requests;
    double capacity, ordered_ratio, demand_bps, buffer_seconds;
    double received_per_second; // all lanes, including out-of-order bodies
    double hol_ratio, worker_cpu, network_wait_ratio, storage_ratio;
    double phase_seconds, prefix_lag_seconds, rtt_ms, ttfb_ms;
    bool slow_origin, reader_starved, building_reserve, waiting_for_cache;
    bool protect_playback; // the main reader has reported its playback state
    bool worker_cpu_available, network_wait_available;
    bool raced; // blocked only for a second try, which leaves received_per_second as it is
    bool foreign, blocked, paused, explore, seeking, eof, retrying, overlap;
    bool memory_pressure, underrun, buffer_valid, cache_target_reached;
    bool reorder_growing, playable_progress, prefix_incomplete, consumer_wanted;
    bool consumer_progress, phase_short, constrained, resources_valid;
    uint64_t ordered_bytes, next_offset, phase_start, phase_bytes;
    uint64_t range_limit, free_raw_bytes, queued_raw_bytes, batch_cap;
    int free_descriptors;
    struct mp_curl_profile profile;
};
struct mp_curl_startup_input {
    int max_requests;
    int previous_requests;
    bool independent, secondary;
    int fixed_requests;
    double demand_bps;
    double rtt_ms;
    double ttfb_ms;
    double response_ms; // shortest repeated answer, including the RTT
    uint64_t receive_window_bytes;
    uint64_t multiplex_range_bytes;
    int64_t now_ns;
    int64_t startup_age_ns;
    int64_t prefix_wait_ns;
    bool seeking;
};
// Called on the worker's 250 ms tick. May request restoration/rescue, but never
// advances a comparison or starts speculative work without completed feedback.
void mp_curl_controller_tick(struct mp_curl_controller *c, const struct mp_curl_observation *o);
// A completed ordinary observation or one exact requested phase. START_PHASE
// is applied only after its raw/descriptor shape is admitted by the worker.
int mp_curl_controller_decide(struct mp_curl_controller *c, const struct mp_curl_observation *o);
int mp_curl_controller_best(const struct mp_curl_controller *c, int maximum);
double mp_curl_path_rtt_ms(double tcp_rtt_ms, double connect_rtt_ms, double ttfb_ms);
// Additional independent sockets are for long paths that need them.
int mp_curl_playback_limit(int maximum, int serving, double demand_bps, double rtt_ms,
                           bool independent);
// Keep the batch volume when the same path uses a different lane count.
uint64_t mp_curl_range_share(uint64_t size, int before, int after);
// The piece for this many requests. before is the count that the size belongs
// to, 0 while the first one is still being found.
uint64_t mp_curl_range_for_count(uint64_t size, int before, int lanes,
                                 uint64_t room, uint64_t maximum);
// One batch wanted on the path and the piece affordable now. Both zero
// when the ordinary startup and short-path rules suffice.
struct mp_curl_range_plan {
    uint64_t batch, piece;
};
struct mp_curl_range_plan mp_curl_playback_range(double demand, double rtt, int lanes,
                                                uint64_t maximum, uint64_t room);
// Recent body delivery in three successive round trips on one socket.
struct mp_curl_flight {
    int64_t start_ns, last_ns;
    uint64_t current, previous, older;
    uint64_t rounds[10]; // the last complete ones
    unsigned round;
    int64_t lost_ns; // when a packet was last missing
};
void mp_curl_flight_add(struct mp_curl_flight *f, int64_t now, int64_t rtt, uint64_t bytes);
// A packet is missing. The sender now takes its window down to 70 percent, and
// what it sent before that still arrives for one more round trip.
void mp_curl_flight_lost(struct mp_curl_flight *f, int64_t now, int64_t rtt);
uint64_t mp_curl_flight_bytes(const struct mp_curl_flight *f, int64_t now, int64_t rtt);
bool mp_curl_near_race(double quiet, double wait, double buffer);
// Nothing for longer than the pause between two flights. A full line makes its
// round trip longer, and that is how long this reply waited for its first byte.
bool mp_curl_reply_silent(int64_t quiet, int64_t rtt, int64_t first_byte);
// What the connection can carry. Small pieces do not fill its window in every
// round trip, so the best one of the last ten says more than the latest.
uint64_t mp_curl_flight_best(const struct mp_curl_flight *f, int64_t now, int64_t rtt);
bool mp_curl_second_way(const struct mp_curl_flight *flight, int64_t now, int64_t rtt,
                        uint64_t remaining, const struct mp_curl_flight *idle);
bool mp_curl_drain_loser(const struct mp_curl_flight *flight, int64_t now, int64_t rtt,
                         uint64_t remaining);
uint64_t mp_curl_window_piece(uint64_t limit, uint64_t flight, double rounds);
double mp_curl_refill_rate(double rate, int64_t forward, int64_t limit, uint64_t room, bool full);
uint64_t mp_curl_refill_piece(double rate, double rtt, int lanes, uint64_t limit);
int mp_curl_restart_guard_ms(int64_t rtt_us, int64_t before, int64_t after);
uint64_t mp_curl_restart_bytes(double rate, double wait, double fps,
                               uint64_t decoder, uint64_t room);
uint64_t mp_curl_restart_piece(uint64_t limit, uint64_t left, uint64_t flight, uint64_t sum, int lanes);
bool mp_curl_drain_tail(const struct mp_curl_flight *flight, int64_t now, int64_t rtt,
                        uint64_t remaining, int64_t asked_ns);
// The player needs this prefix for the next picture. Start it in offset
// order as soon as the seek probe validates the new position.
uint64_t mp_curl_seek_batch(uint64_t size, uint64_t scheduled, int lanes, uint64_t target);
// Limit speculative requests during a seek. The next missing range can
// always start when there is no work in flight.
uint64_t mp_curl_seek_range(uint64_t size, uint64_t outstanding, double rate, double rtt_ms);
// Connections share neither transport credit nor congestion control. Multiple
// requests on one connection can hide response time but share both limits.
int mp_curl_connection_count(int maximum, double demand_bps, double rtt_ms,
                             double response_ms, uint64_t window, double bytes_per_second);
// Physics-based initial/seek lane count: stays at 1 when a proven, healthy
// single-request prior satisfies demand without a stalled prefix; otherwise
// sizes immediately to clear TCP IW10 slow-start and per-socket receive-window
// ceilings.
int mp_curl_controller_startup_requests(const struct mp_curl_controller *c,
                                        const struct mp_curl_startup_input *input);
