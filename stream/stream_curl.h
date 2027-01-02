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
#include <stdint.h>

#include "config.h"

#include <libavformat/avio.h>

#include "curl_controller.h"

struct mpv_global;
struct demuxer;
struct mp_cancel;
struct mp_curl_arrivals;
struct mp_curl_connect_probe;
struct mp_curl_link_reading;

// Initialize libcurl state, must be called before stream_curl is used.
void mp_curl_global_init(struct mpv_global *global);
// Ends the transport thread. The requests it still holds, a preconnect for
// one, hold option caches, so this runs while the options exist.
void mp_curl_global_uninit(struct mpv_global *global);

struct mp_curl_capabilities {
    bool http2, http3, alt_svc, quic_batching;
    int hw_aes;
    unsigned version;
    const char *tls_backend;
};
void mp_curl_get_capabilities(struct mp_curl_capabilities *capabilities);
bool mp_curl_valid_origin(const char *origin);

// Playback facts the player supplies to the transport, every 250 ms and at cache transitions.
// Rates are bits/s of media consumption (already scaled by speed); negative
// values are unknown.
struct mp_curl_playback_state {
    double buffer_seconds;
    double video_fps;
    double cache_wait_seconds; // forward media duration needed before restart
    double retry_buffer_seconds; // shortest reserve among selected demuxers
    int64_t fw_bytes, max_fw_bytes;
    double speed;
    double audio_bitrate, video_bitrate;
    bool idle, underrun, eof, paused_for_cache, user_paused, seeking, restart_complete;
};

// Never blocks on the transport; the latest state wins.
void mp_curl_set_playback_state(struct mpv_global *global,
                                const struct mp_curl_playback_state *state);
// Whether any curl stream is open, i.e. whether playback state is wanted.
bool mp_curl_has_streams(struct mpv_global *global);
// Seconds of media to keep behind the first picture after a distant TCP gap.
double mp_curl_restart_guard(struct mpv_global *global);

// Only the contiguous prefix of the measured film, excluding racing replies.
struct mp_curl_ordered {
    int64_t stream_id;
    uint64_t bytes;
    uint64_t reordered;
    double bitrate;
    bool nearby;
};
struct mp_curl_ordered mp_curl_get_ordered(struct mpv_global *global);

struct mp_curl_lane_metrics {
    int64_t received_bytes;
    double active_seconds;
    int64_t average_bytes_per_second;
    int64_t current_bytes_per_second;
    int64_t peak_bytes_per_second;
    int64_t capacity_bytes_per_second;
    int64_t samples;
};
struct mp_curl_concurrency_metrics {
    int64_t capacity_bytes_per_second;
    double ttfb_ms;
    int64_t samples;
};

#define MP_CURL_MAX_METRIC_STREAMS 64
#define MP_CURL_MAX_METRIC_CONNECTIONS 64

struct mp_curl_stream_metrics {
    int64_t id;
    int64_t readable_bytes, retained_bytes, reorder_bytes;
    bool prefix_publication_available;
    int effective_http_version, http_fallbacks;
    int controller_state, last_reason;
    double urgency;
    int64_t udp_requested, udp_effective;
};

struct mp_curl_origin_metrics {
    int64_t id, cooldown_ms;
    int h2_state, h3_state;
};
struct mp_curl_connection_metrics {
    int64_t id, socket_generation; // opaque, never a descriptor/address
    int http_version; // 0 unknown, 10, 11, 20, 30
    int transport; // 0 unknown, 1 TCP, 2 UDP
    int64_t active_requests;
    int64_t udp_drops; // -1 unavailable
    int64_t receive_requested;
    int receive_status; // 0 untouched, 1 applied, 2 clamped, 3 denied
    int64_t receive_buffer, receive_window; // -1 unavailable
    int64_t unread_bytes, tcp_bytes_received, tcp_out_of_order; // -1 unavailable
    int idle_reason; // enum mp_curl_idle
    double rtt_ms; // -1 unavailable
};

struct mp_curl_protocol_metrics {
    int http_version;
    int64_t ordered_bytes;
    double cpu_ns_per_ordered_byte;
    bool cpu_available;
};

#define MP_CURL_MAX_SAMPLES 64
struct mp_curl_sample {
    int requests, http_version, source, winner;
    int64_t range_bytes, ordered_bps, updated_ms, samples, demand_bps;
    double ttfb_ms, path_rtt_ms;
};

struct mp_curl_metrics {
    int64_t baseline_raw_bytes, allocated_raw_bytes, reserved_socket_bytes;
    int64_t desired_extra_bytes, committed_extra_bytes, range_grant_bytes;
    bool primary_origin_match;
    int num_samples;
    struct mp_curl_sample samples[MP_CURL_MAX_SAMPLES];
    int64_t active_requests;
    int64_t peak_active_requests;
    int64_t active_streams;
    int64_t peak_active_streams;
    int64_t requests_per_stream;
    int64_t range_bytes;
    int64_t ring_bytes;
    int64_t outstanding_range_bytes;
    int64_t started_requests;
    int64_t finished_requests;
    int64_t failed_requests;
    int64_t retry_attempts, competing_requests, rescues_won, rescues_lost;
    int64_t received_bytes;
    int64_t ordered_available_bytes, consumer_delivered_bytes;
    int64_t readable_bytes, retained_bytes, reorder_bytes;
    int64_t copy_in_bytes, copy_out_bytes, reorder_copy_bytes;
    int64_t body_callbacks, worker_iterations, coalesced_wakeups;
    int64_t head_of_line_events;
    double reorder_wait_seconds, oldest_gap_seconds;
    double perform_wall_seconds, dispatch_wall_seconds, poll_wall_seconds;
    // Callback wall time is nested in perform (or dispatch on unpause).
    bool callback_time_included;
    bool snapshot_truncated;
    int num_streams, num_connections, num_origins;
    struct mp_curl_origin_metrics origins[64];
    struct mp_curl_stream_metrics streams[MP_CURL_MAX_METRIC_STREAMS];
    struct mp_curl_connection_metrics connections[MP_CURL_MAX_METRIC_CONNECTIONS];
    struct mp_curl_protocol_metrics protocols[3]; // HTTP/1.1, HTTP/2, HTTP/3
    int64_t average_received_bytes_per_second;
    int64_t peak_received_bytes_per_second;
    int64_t current_received_bytes_per_second;
    double elapsed_seconds;
    // Lifetime worker CPU and wall clocks; wall time includes idle/poll waits.
    double curl_thread_cpu_seconds;
    double curl_thread_wall_seconds;
    bool curl_thread_cpu_available;
    // Sampled on consumer read/wait boundaries, deduplicated by thread.
    // This includes other work on those threads, not only stream copies.
    double consumer_cpu_seconds;
    bool consumer_cpu_available;
    // Summed wall time across streams (not CPU time), including ongoing
    // producer-full and consumer-empty intervals in every snapshot.
    double ring_wait_seconds;
    double consumer_wait_seconds;
    // Consumer wait while later queue bytes were already retained: the
    // cost of ordered delivery, not of the network as a whole.
    double head_of_line_seconds;
    int64_t peak_reorder_bytes;     // retained bytes beyond the first gap
    int64_t physical_connections;   // distinct connections of active transfers
    double streams_per_connection; // connected active requests / connections
    // Worker wake-up delay past its deadline: largest since the previous
    // snapshot, and for the worker's lifetime.
    double recent_lateness_ms;
    double peak_lateness_ms;
    // Last completed one-second deadline window; conservative histogram bounds.
    double lateness_p50_ms, lateness_p99_ms;
    bool lateness_available;
    // Sockets as the kernel reports them (-1 unavailable). RTT is the kernel's
    // smoothed TCP RTT, never request time-to-first-byte.
    int64_t open_sockets;
    int64_t sockets_opened;
    double tcp_rtt_min_ms, tcp_rtt_max_ms;
    int64_t max_socket_receive_buffer;
    int64_t host_rmem_max, host_autotune_max;
    int hw_aes;
    int64_t playback_epoch, stale_controls, rejected_controls;
    bool background_network;
    double declared_bitrate; // bits/s demand prior from configured facts
    // Playback state as the transport sees it.
    int64_t playback_state_updates; // player reports received
    double playback_buffer_seconds;
    double playback_demand_bitrate; // bits/s used as demand, 0 unknown
    bool playback_user_paused;
    int64_t selected_requests;
    double ttfb_ms;
    int64_t capacity_bytes_per_second;
    int64_t capacity_samples;
    int64_t stream_id;
    struct mp_curl_lane_metrics lanes[MP_CURL_MAX_LANES];
    struct mp_curl_concurrency_metrics concurrency[MP_CURL_MAX_LANES];
};

// Read a curl-thread snapshot of counters retained for this mpv core's lifetime.
// Logical lanes are concurrent request slots, not operating system threads.
// Returns false until the curl backend has been initialized.
bool mp_curl_get_metrics(struct mpv_global *global,
                         struct mp_curl_metrics *metrics);

// The last few seconds of every connection, oldest reading first, for a host
// that wants to know what holds a stream back. Closed connections stay for
// five seconds.
#define MP_CURL_LINK_READINGS 48
struct mp_curl_link {
    int64_t socket_generation;
    int64_t path; // the same for connections between the same two ends, 0 unknown
    struct mp_curl_link_reading *readings;
    int num_readings;
};
struct mp_curl_links {
    int64_t now_us;
    struct mp_curl_link *links;
    int num_links;
    struct mp_curl_trial trial; // ended_ns 0: none yet
};
struct mp_curl_links *mp_curl_get_links(void *talloc_ctx, struct mpv_global *global);

// Both block, on the calling thread, and neither touches the stream.
bool mp_curl_trace_arrivals(struct mpv_global *global, int64_t socket_generation,
                            struct mp_cancel *cancel, struct mp_curl_arrivals *arrivals);
// Connects once more between that socket's two ends. False also when it is not
// the time: see curl-link-probe.
bool mp_curl_probe_connect(struct mpv_global *global, int64_t socket_generation,
                           struct mp_cancel *cancel, struct mp_curl_connect_probe *probe);

// Host transport control (curl-transport-control, format 2). A configure
// installs one playback's media facts under a strictly newer epoch; an update
// changes live host state for the current epoch only. Facts <= 0 are unknown.
struct mp_curl_control {
    int max_requests, fixed_requests, http_mode;
    bool explore;
    int64_t joint_extra_grant;
    char primary_origin[512];
    int num_samples;
    struct mp_curl_sample samples[MP_CURL_MAX_SAMPLES];
    int op; // 0 configure, 1 update
    int64_t epoch; // > 0
    // op 0. Bitrates are bits/s, sizes bytes, durations seconds.
    double source_bitrate, delivery_bitrate;
    int64_t source_size, delivery_size;
    double source_duration, delivery_duration;
    bool direct_file; // delivered bytes are the original file
    // op 1: the host is fetching other data from the network (e.g. previews).
    bool background_network;
    bool app_hidden; // background audio may continue, without opening spares
    bool suspend_retries; // app is in the background without audio playback
};

// False when a configure conflicts with the installed one for its epoch.
// Older epochs and updates for another epoch are ignored and counted.
bool mp_curl_set_control(struct mpv_global *global,
                         const struct mp_curl_control *control);

// Start connecting to the origin of an http(s) `url` and return at once. The
// connection waits in this core's pool for the first request of a later load.
// False when `url` has no such origin. Local addresses are refused without
// `allow_home` or with --curl-allow-home=no.
bool mp_curl_preconnect(struct mpv_global *global, const char *url, bool allow_home);

// Open `url` via mpv's libcurl backend and wrap it as a fresh AVIOContext.
// On success returns 0, fills *pb_out with the new context, and sets *data to
// an opaque handle that must later be passed to mp_curl_avio_close() to
// release all associated resources.
// Returns AVERROR(ENOSYS) when this backend doesn't handle the URL.
// Returns AVERROR(EINVAL) when the URL's protocol is rejected by
// `whitelist`/`blacklist`.
// `flags` is the AVIO_FLAG_* mask passed to AVFormatContext.io_open.
// If `options` has `protocol_whitelist` or `protocol_blacklist` entries they
// override the explicit `whitelist`/`blacklist` arguments (same as FFmpeg).
int mp_curl_avio_open(struct demuxer *demuxer, AVIOContext **pb_out,
                      void **data, const char *url, int flags,
                      AVDictionary **options,
                      const char *whitelist, const char *blacklist);

// Tear down an AVIOContext previously produced by mp_curl_avio_open().
void mp_curl_avio_close(AVIOContext *pb, void *data);
