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

#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#if defined(__linux__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#define HAVE_SOCKET_PROBES 1
#elif defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#define HAVE_SOCKET_PROBES 1
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#define HAVE_SOCKET_PROBES 0
#endif
#if defined(__linux__)
#include <sys/auxv.h>
#if (defined(__arm__) || defined(__aarch64__)) && __has_include(<asm/hwcap.h>)
#include <asm/hwcap.h>
#endif
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#if defined(_WIN32) && (defined(__x86_64__) || defined(__i386__))
#include <intrin.h>
#endif

#include <curl/curl.h>

#include <libavformat/avio.h>
#include <libavformat/version.h>
#include <libavutil/avstring.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>

#include "stream.h"
#include "stream_curl.h"
#include "curl_controller.h"
#include "curl_budget.h"
#include "curl_range.h"
#include "curl_link.h"
#include "curl_policy.h"
#include "curl_home.h"

#include "common/common.h"
#include "common/global.h"
#include "common/msg.h"
#include "cookies.h"
#include "demux/avio_crypto.h"
#include "demux/demux.h"
#include "misc/bstr.h"
#include "misc/ctype.h"
#include "misc/dispatch.h"
#include "misc/path_utils.h"
#include "misc/random.h"
#include "misc/thread_tools.h"
#include "mpv/client.h"
#include "mpv_talloc.h"
#include "network.h"
#include "options/m_config.h"
#include "options/m_option.h"
#include "options/options.h"
#include "options/path.h"
#include "osdep/threads.h"
#include "osdep/timer.h"

static const bstr curl_schemes[] = {
    bstr0_lit("http"),
    bstr0_lit("https"),
    // When libcurl supports FTP, claim these URLs to reject them before lavf.
    bstr0_lit("ftp"),
    bstr0_lit("ftps"),
};

// Special args for use by lavf. Matches lavf/http.c "offset"/"end_offset" opts.
// `offset` is the inclusive starting byte.
// `end_offset` is the exclusive upper bound (0 = unbounded).
struct curl_open_args {
    struct demuxer *reader;
    int64_t offset;
    int64_t end_offset;
};

struct curl_opts {
    bool enabled;
    bool allow_home;
    int max_redirects;
    int max_retries;
    double connect_timeout;
    int64_t buffer_size;
    int64_t read_size;
    int64_t max_request_size;
    int parallel_requests;
    int spare_connections, spare_seconds;
    int fixed_requests, http_mode;
    bool explore;

};

// Older lavf has a bug with nested IO cleanup, so don't enable curl by default.
// <https://code.ffmpeg.org/FFmpeg/FFmpeg/pulls/23082>
#if LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(62, 15, 101)
#define CURL_BY_DEFAULT
#elif LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(62, 12, 102) && LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(62, 13, 0)
#define CURL_BY_DEFAULT /* 8.1 backport */
#elif LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(62, 3, 103) && LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(62, 4, 0)
#define CURL_BY_DEFAULT /* 8.0 backport */
#endif

#define OPT_BASE_STRUCT struct curl_opts
const struct m_sub_options curl_conf = {
    .opts = (const struct m_option[]) {
        {"enabled", OPT_BOOL(enabled)},
        {"allow-home", OPT_BOOL(allow_home), .flags = UPDATE_DEMUXER},
        {"max-redirects", OPT_INT(max_redirects), M_RANGE(0, 100)},
        {"max-retries", OPT_INT(max_retries), M_RANGE(0, 100)},
        {"connect-timeout", OPT_DOUBLE(connect_timeout), M_RANGE(0, 600)},
        {"buffer-size", OPT_BYTE_SIZE(buffer_size),
            M_RANGE(2 * CURL_MAX_WRITE_SIZE, M_MAX_MEM_BYTES)},
        {"read-size", OPT_BYTE_SIZE(read_size),
            M_RANGE(CURL_MAX_WRITE_SIZE, CURL_MAX_READ_SIZE)},
        {"max-request-size", OPT_BYTE_SIZE(max_request_size),
            M_RANGE(0, M_MAX_MEM_BYTES)},
        {"parallel-requests", OPT_INT(parallel_requests), M_RANGE(1, MP_CURL_MAX_LANES)},
        {"fixed-requests", OPT_INT(fixed_requests), M_RANGE(0, MP_CURL_MAX_LANES)},
        {"spare-connections", OPT_INT(spare_connections), M_RANGE(-1, 4)},
        {"spare-seconds", OPT_INT(spare_seconds), M_RANGE(0, 300)},
        {"explore", OPT_BOOL(explore)},
        {"http-mode", OPT_CHOICE(http_mode, {"auto", 0}, {"tcp", 1}, {"http1", 2}, {"prefer-h3", 3})},
        {0}
    },
    .defaults = &(const struct curl_opts) {
#ifdef CURL_BY_DEFAULT
        .enabled = true,
#endif
        .allow_home = true,
        .max_redirects = 16,
        .max_retries = 5,
        .connect_timeout = 30,
        .buffer_size = 8 << 20, // one core-wide baseline
        .read_size = 256 << 10,
        .max_request_size = 16 << 20,
        .parallel_requests = 4,
        .spare_connections = -1,
        .explore = true,
    },
    .size = sizeof(struct curl_opts),
};

static const bstr *curl_scheme_lookup(bstr url)
{
    bstr scheme = mp_split_proto(url, NULL);
    for (int i = 0; i < MP_ARRAY_SIZE(curl_schemes); i++) {
        if (bstrcasecmp(scheme, curl_schemes[i]) == 0)
            return &curl_schemes[i];
    }
    return NULL;
}

// All rate state is owned by the curl thread. Snapshot readers use its dispatch
// queue, so a body callback requires no locks or per-chunk atomic operations.
#define RATE_BUCKET_NS MP_TIME_MS_TO_NS(250)
#define RATE_BUCKETS 8
struct curl_rate {
    uint64_t bytes;
    int64_t started_ns;
    int64_t bucket_id[RATE_BUCKETS];
    uint64_t bucket_bytes[RATE_BUCKETS];
    int64_t peak;
    int users;
    int64_t active_started_ns;
    int64_t active_ns;
};

#define MP_CURL_MAX_SOCKETS 64

// A socket libcurl opened through us. Entries live as long as the core: a
// pooled connection outlives the transfers that used it.
struct curl_socket_info {
    curl_socket_t fd; // CURL_SOCKET_BAD when the entry is free
    bool tcp;
    CURL *opener; // the request that opened it, maybe gone by now
    int64_t opened_ns;
    int64_t unconnected_ns; // when the loop first saw it so
    uint64_t charge;
    uint64_t inode;
    int64_t udp_drops;
    int64_t receive_requested;
    int receive_status;
    int64_t receive_buffer; // effective SO_RCVBUF read-back, -1 unknown
    struct mp_curl_tcp_state state; // as of the last sample
    int64_t max_window; // largest one advertised so far
    bool window_exercised; // and the connection has used it for a while
    // The last few seconds of a connection, kept for a while after it closes:
    // what it carried still counts for a host that asks once a second.
    struct mp_curl_link_reading *readings;
    int num_readings, next_reading;
    struct mp_curl_flight flight;
    int64_t out_of_order; // the count that the flight knows about
    int64_t last_rate; // bytes/s on the last measured request, including setup
    int64_t body_bytes; // our own count, where the kernel keeps none
    int64_t traced_ns; // when the last arrival trace began
    int64_t closed_ns;
    bool cut; // no request can use it any more
    struct sockaddr_storage peer;
    unsigned peer_length;
    int64_t generation;
    int64_t connection_id; // CURLINFO_CONN_ID + 1; 0 not yet associated
    int http_version;
    // Cached with the 500ms socket probes. ACTIVESOCKET is completion-oriented;
    // in-flight transfers also match this kernel connection tuple.
    int family, local_port, peer_port;
    uint8_t local_address[16], peer_address[16];
    bool endpoints_valid;
    int64_t path; // the same for sockets between the same two ends, 0 unknown
};

// Each probe is one more connection to somebody's server. A firewall that
// drops an address for connecting too often counts to 20 a minute at most
// with iptables' defaults, and a film's own requests need four or five.
#define MP_CURL_PROBES_PER_MINUTE 15
#define MP_CURL_PROBE_FAILURES 3
// The server counts them whoever asks, so this outlives a core.
struct curl_probes {
    int family, port;
    uint8_t address[16];
    int64_t started_ns[MP_CURL_PROBES_PER_MINUTE], next_ns;
    int next;
    int failures; // in a row
};
static mp_static_mutex probed_lock = MP_STATIC_MUTEX_INITIALIZER; // never taken by a curl thread
static struct curl_probes probed[32];
static bool probe_running; // never two at once

// Read by consumers only at their sampling boundary, never body callbacks.
// Deduplicate by thread: nested streams can share one demux reader thread.
#define MP_CURL_MAX_CONSUMERS 64
struct curl_consumer_cpu {
    uint64_t generation;
    unsigned users;
    int64_t last_cpu_ns, total_ns, next_sample_ns;
    bool valid;
};
static atomic_uint_fast64_t next_consumer_generation = 1;
static _Thread_local uint64_t consumer_thread_generation;

struct curl_ctx {
    mp_thread thread;
    struct mp_dispatch_queue *dispatch;
    CURLM *multi;
    CURLM *trial;
    int64_t trial_id, next_pool_id;
    int trial_users, trial_http_mode;
    bool in_completions;
    bool path_changed; // clear the pools outside libcurl callbacks
    CURLSH *share; // process-wide; NULL if it could not be created
    bool exit;

    // Set when libcurl cannot be used anymore.
    const char *error;
    atomic_bool failed;
    int active_requests;
    int peak_active_requests;
    atomic_int active_streams, restart_guard_ms;
    int peak_active_streams;
    int requests_per_stream;
    int64_t range_bytes;
    int64_t ring_bytes;
    uint64_t started_requests;
    uint64_t finished_requests;
    uint64_t failed_requests;
    uint64_t retry_attempts, competing_requests, rescues_won, rescues_lost;
    struct curl_rate traffic;
    int64_t thread_started_ns;
    int64_t thread_cpu_started_ns;
    int64_t thread_cpu_ns, next_tick_ns, last_cpu_ns;
    uint64_t protocol_ordered[4], protocol_previous[4];
    struct mp_curl_protocol_metrics protocol_metrics[3];
    uint64_t ordered_bytes, copy_in_bytes, body_callbacks, iterations;
    int64_t perform_ns, dispatch_ns, poll_ns;
    // Retired stream totals. Live consumer counters stay under priv.mtx.
    uint64_t delivered_bytes, coalesced_wakeups, hol_events;
    int64_t retired_consumer_wait_ns, retired_hol_ns, retired_gap_ns;
    struct priv *streams; // worker-owned intrusive registry, no playback cap
    struct warm_request *warm;
    struct preconnect *preconnects;
    // What the last preconnect measured, for the load that reuses its socket.
    char preconnect_origin[512];
    double preconnect_rtt_ms;
    int64_t preconnect_started_ns, preconnect_ready_ns;
    struct curl_handle_ref *handles; // active handles, no libcurl enumeration
    int64_t experiment_stream;
    int64_t raw_epoch;
    double worker_cpu, demand_ewma, recent_demand;
    int64_t cpu_window_ns, demand_started_ns, demand_window_ns;
    bool worker_cpu_available;
    struct mp_curl_playback_state playback_state;
    struct mp_curl_budget budget;
    struct curl_rate ring_wait;
    // Sockets and host limits, owned by the curl thread.
    struct curl_socket_info sockets[MP_CURL_MAX_SOCKETS];
    uint64_t sockets_opened;
    int64_t open_socket_count;
    int64_t pass_ns; // start of this pass of the loop, the time for deadlines
    bool socket_snapshot_truncated;
    int64_t next_socket_sample_ns, next_link_sample_ns;
    mp_rand_state link_sample_rand;
    mp_mutex watch_lock; // a trace reads a socket this thread may close
    struct socket_watch *watches;
    int64_t last_path;
    struct mp_curl_trial last_trial;
    int64_t host_rmem_max;      // unprivileged SO_RCVBUF ceiling, -1 unknown
    int64_t host_autotune_max;  // receive autotuning ceiling, -1 unknown
    int64_t adv_win_scale;      // signed Linux tcp_adv_win_scale, INT64_MIN unknown
    int hw_aes;                 // 1 yes, 0 no, -1 unknown
    // Player state handed over without waiting for this thread.
    mp_mutex state_lock;
    struct curl_consumer_cpu consumer_cpu[MP_CURL_MAX_CONSUMERS];
    bool consumer_snapshot_truncated;
    int64_t retired_consumer_cpu_ns;
    bool consumer_cpu_seen, consumer_cpu_incomplete;
    struct mp_curl_playback_state pending_state;
    bool state_pending;
    // Applied on the curl thread. The player owns pause and buffer state;
    // the host's control supplies facts and live host state.
    int64_t epoch;
    struct mp_curl_control configured;
    int64_t stale_controls, rejected_controls;
    bool background_network;
    int64_t state_updates;
    double declared_bitrate, file_bitrate;
    double observed_bitrate;
    double video_bitrate;      // of this film when its pictures last played
    int64_t reorder_bytes, peak_reorder_bytes;
    // Worker wake-up lateness past its own deadline; recent is since the
    // last metrics snapshot. Both owned by the curl thread.
    int64_t recent_lateness_ns;
    int64_t peak_lateness_ns;
    // 0 then power-of-two microsecond upper bounds; no allocation/sorting.
    uint64_t lateness_bins[32], lateness_samples;
    int64_t next_lateness_window_ns;
    int64_t lateness_window_max_ns;
    double lateness_p50_ms, lateness_p99_ms;
    bool lateness_available;
    struct curl_rate lanes[MP_CURL_MAX_LANES];
    int64_t lane_capacity[MP_CURL_MAX_LANES];
    int64_t lane_samples[MP_CURL_MAX_LANES];
    int64_t next_stream_id;
    int spare_seconds;          // of the stream opened last
    int64_t stream_id;
    int selected_requests;
    double ttfb_ms;
    int64_t capacity;
    int64_t capacity_samples;
    struct mp_curl_concurrency_metrics concurrency[MP_CURL_MAX_LANES];
    double media_bitrate;
    double buffer_seconds;
    uint64_t pause_serial;
    bool playback_paused;
    bool playback_seeking;
    int64_t paused_ns;
    int64_t pause_started_ns;
    int64_t idle_since_ns; // no request active; INT64_MAX: connections closed
    int64_t retired_ns; // one pool flush per batch of silent requests
};

struct priv;

enum curl_handle_kind {
    CURL_HANDLE_PRIMARY,
    CURL_HANDLE_DYNAMIC,
    CURL_HANDLE_WARM,
    CURL_HANDLE_PRECONNECT, // no stream; see struct preconnect
};

struct curl_handle_ref {
    enum curl_handle_kind kind;
    struct priv *p;
    struct curl_socket_info *socket; // compare connection_id: slots are reused
    CURL *handle;
    CURLM *pool; // non-NULL exactly while attached
    int64_t pool_id;
    struct curl_handle_ref *next;
    int64_t connection_id;
    int64_t expected_id; // the connection its piece was measured for, or 0
    int http_version;
    int lane;
    int64_t started_ns;
    int64_t first_byte_ns;
    uint64_t received;
    bool blocked;
    bool home_denied;
    bool requested_h3;
    bool fresh_connection;
    int64_t last_progress_ns;
    int64_t doubt_ns; // the loop was away, no sign of life has come since
    bool asked_anew;  // because of that, and never twice without a byte
    uint64_t pause_serial;
    uint64_t generation;
};

struct warm_request {
    int64_t until_ns, latest_ns; // the second while bytes of the rest arrive
    int64_t rtt_ns;
    struct curl_slist *headers;
    bool opening;
    size_t left; // of the old reply when it was given up
    struct curl_handle_ref ref;
    struct warm_request *next;
};

// What lies at the end of a distant film, usually its index. Reading it
// beside the opening batch lets that batch go on.
struct tail_request {
    struct curl_handle_ref ref;
    uint64_t start;
    size_t size;
    uint8_t *data;
    // Protected by priv.mtx.
    size_t received;
    bool failed;
    bool waiting; // for a place among the requests of the film
};

// A connection opened before the load that will use it. No stream owns the
// request: when it completes, its connection stays in the core's pool.
struct preconnect {
    struct curl_handle_ref ref; // kind and handle only
    struct preconnect *next;
    char origin[512];
    int64_t started_ns;
    int64_t ready_ns; // its connection was up and its request went out
    bool awaited; // a load's first request is held back for its connection
    bool inherited; // a stream rode it while its own reply was still due
    struct curl_ctx *ctx;
    bool allow_home;
    bool check; // only asks whether the server lets in a further connection
    bool refused; // it did not
};

#define MP_CURL_INITIAL_RANGES 32
#define MAX_HOST_CONNECTIONS (MP_CURL_MAX_LANES + 2L)

// One server, one backoff. Keep the deadline until all rejected requests
// have delivered new bytes, even if other lanes are still succeeding.
struct server_retry {
    int64_t resume_ns, deadline_ns, refusal_ns, first_close_ns;
    uint64_t served_before_close;
    int pending;
    int lanes, requests;  // before the first refusal
    bool primary, peer_served, must_wait;
    bool after;           // the wait comes from Retry-After
    bool limited;         // the server said so: 403 or 429
    bool outage;          // a retry failed too, and nobody was served meanwhile
    bool closes_only;     // no HTTP refusal in this batch
    bool busy_only;       // nothing but 503, and no limit known before
};

// Retain unpublished data for retry checks. Published blocks can retire
// as the reader takes them, unless a racing transfer needs the same prefix.
struct range_desc {
    uint64_t start, end;  // absolute [start, end)
    struct mp_curl_range data;
    // Curl thread only.
    size_t received;      // contiguous bytes stored from start
    struct dynamic_request *request; // transfer filling it, NULL if none
    struct dynamic_request *challenger; // one spare lane fetching the same suffix
    int retry_count;
    bool retry_pending;
    bool fresh_connection; // the next attempt may use another transfer slot
    bool retry_h2;
    bool rescued;
    int64_t overtaken_ns;
    int64_t held_ns;      // since when it waits for a connection at work, or 0
    // Protected by priv.mtx.
    size_t published;     // bytes the consumer may read, <= received
    size_t consumed;      // bytes the consumer has taken
    size_t retained; // received snapshot under mtx, including hidden bytes
    bool complete;        // every byte is published
    int protocol_index; // protocol which supplied this range's fresh bytes
};

// A network transfer slot. Slots are independent of range storage, so a
// finished transfer can start the next range while its bytes wait to be read.
struct dynamic_request {
    struct curl_handle_ref ref;
    CURL *curl;
    struct range_desc *range; // range being fetched, NULL when idle
    uint64_t served_at_start;
    size_t fetch_pos;         // next offset in range this transfer writes
    size_t length; // range size; the descriptor may be recycled
    bool response_ok;
};

// Per-stream state, owned by the curl thread.
struct priv {
    struct mp_log *log;
    struct mpv_global *global;
    struct curl_ctx *ctx;
    struct stream *s;
    struct priv *metric_next;
    bool metric_linked;
    bool nested, foreign_nested, confirming_outage;

    struct curl_opts *opts;
    struct mp_curl_controller controller;
    int64_t epoch;
    uint64_t ring_allocation, queue_allocation, phase_reservation;
    size_t cache_room; // unused packet cache, protected by mtx
    uint64_t total_ordered, phase_ordered_start, phase_consumer_start;
    int64_t phase_wall_ns, phase_poll_ns, phase_hol_ns, phase_ring_ns;
    uint64_t control_start, control_end;
    int64_t control_started_ns;
    double control_lag;
    bool control_phase, phase_invalid;
    int phase_http;
    int64_t next_controller_ns;
    CURLM *pool;
    int64_t pool_id;
    int http_mode;
    bool pool_transition;
    int http_limit; // monotonic downgrade: 0, 20 (TCP), 11 (HTTP/1.1)
    int http_fallbacks, last_reason;
    bool h3_advertised;
    bool split_h2;
    bool auto_prefer_h1;
    bool auto_h3_active;
    bool auto_h3_refused; // no buffer for it, until more memory is granted
    struct mp_curl_h3_watch h3_watch;
    bool udp_limited;
    int64_t udp_requested, udp_effective;
    double urgency;
    int64_t startup_ns;
    bool seek_probe;
    bool seek_pending, restart_rescued;
    uint64_t seek_reader_start, restart_end, decoder_bytes;
    int64_t restart_generation, last_jump_ns;
    uint64_t jump; // counted by the reader
    uint64_t last_jump;
    bool scrubbing;
    bool resuming; // opens the file only to go to another place in it
    uint64_t scrub_end;
    bool keep_warm;
    int evidence_http;
    int64_t next_service_ns;
    char origin[512];
    struct mp_network_opts *net_opts;
    bstr cookies; // immutable snapshot, read once by the opener

    CURL *curl;
    struct curl_handle_ref primary_ref;
    struct curl_slist *headers;
    struct curl_slist *range_headers; // shared by dynamic handles; owns If-Range
    char *url;
    const bstr *scheme;
    bool refreshing;
    char *redirect; // a cross-origin Location the opening request stopped at
    int redirects;
    bool plain_target, target_reused, single_use;

    // Stream parameters
    bool seekable;
    int64_t content_size; // -1 if unknown
    int64_t start_offset; // requested initial byte offset, immutable after open
    char *server_filename; // from Content-Disposition, NULL if absent
    // Copied on the curl thread before the probe completes: the easy handle
    // belongs to that thread, and the strings it returns live only as long as
    // the transfer does.
    char *probe_mime_type;
    char *probe_effective_url;

    // Producer state. Only touched by the curl thread.
    uint64_t request_start;    // absolute byte position of next request
    uint64_t request_received; // bytes received in the current request
    uint64_t request_end;      // exclusive byte cap (0 = unbounded)
    int retry_count;           // consecutive failed attempts at request_start
    struct server_retry retry;
    int lane_limit;
    int64_t recover_lane_ns, last_body_ns, close_limit_ns;
    int64_t restored_ns;
    int queued_connections;    // new ones without an answer on this stream
    int64_t queued_ns;         // the last of them
    int64_t probe_wait_ns;
    bool lane_probed;          // the ceiling rose since the last refusal
    bool probe_held;           // and that many connections delivered at once
    int64_t next_spare_ns;
    int spares_opened;
    int recover_requests;
    int before_widen;
    bool response_ok;          // current response matches the requested bytes
    bool reply_ranged;         // current response is a 206 byte range
    bool whole_file;           // ask for the file without a range
    bool reply_eof;            // current response marks the end of the file

    // Parallel ranged prefetch. Transfers write straight into an ordered
    // queue of ranges after the primary request; the consumer reads the
    // queue once the ring holds nothing earlier.
    struct dynamic_request *requests;
    int num_requests;
    struct range_desc *ranges; // circular queue, num_ranges entries
    int num_ranges;
    char *validator;           // strong ETag or Last-Modified for If-Range
    bool validator_is_date;
    uint64_t primary_end;
    struct range_desc primary_suffix; // a second way to finish the opening ring
    uint64_t next_schedule;
    bool dynamic_started;
    void (*deferred)(struct priv *p); // outside callbacks, before the next dispatch
    bool dynamic_supported;
    int requests_before_refusal;
    bool cancelled_peer;
    bool long_request;
    bool slow_origin;
    bool checked_history[2]; // for HTTP/1.1, for a shared connection
    bool primary_done;
    bool primary_retry_h2;
    int selected_requests;
    int64_t stream_id;
    size_t segment_size;
    int segment_lanes;
    double ttfb_ms;
    double least_ttfb_ms, least_ttfb_before_ms; // on `path`, in 64 answers each
    double file_bitrate; // remembered while a prefetched file waits for its turn
    double body_rate; // bytes/s after the first byte
    uint64_t range_grant;
    int64_t jumped_ns; // of the last jump on such a path, or 0
    bool heavy_path; // distant, and the film needs much at once, with a loan or without
    bool nearby;
    int nearby_requests; // initial count after one connection fell short
    bool played, cache_full;
    double refill_rate;
    int64_t refill_ns;
    int64_t spread_start_ns, spread_next_ns;
    int spread_sent;
    int answers; // in the newer ones
    int64_t path, connection; // of the newest connection
    int64_t serving_connection; // newest curl connection that delivered a body
    int64_t rejoined;           // the same, when the film went back to it alone
    bool unanswered;            // and the others had given no sign at all
    CURL *reconnected; // a second try for a lost connect, until it answers
    int64_t connect_due_ns; // when to look at a connection under way, or 0
    bool check_due;             // see struct preconnect
    int64_t checked_ns;         // the last one
    int busy, busy_lanes;       // see busy_wait()
    char serving_local[64];
    double connect_rtt_ms;
    bool preconnect_inherited;
    bool opening_planned;
    bool opening_without_rate;
    int64_t primary_response_ns;
    int phase_completed;
    uint64_t served_ranges;
    bool phase_blocked;
    bool phase_raced; // the order of the bytes says nothing, but all of them still do
    int64_t capacity_samples;
    size_t paused_bytes;
    uint64_t generation;
    int transitioning;
    int learning_active;
    int64_t learning_updated_ns;
    int64_t phase_active_ns;
    bool ring_waiting; // curl-thread accounting, independent of resume commands
    bool main_playback, startup, building_reserve;
    uint64_t startup_ordered;
    int64_t startup_progress_ns;
    uint64_t held_offset; // the piece that waits for a busy connection
    int64_t held_ns;      // since then
    int64_t held_primary_ns; // the first request after a jump waits likewise
    bool hold_front;      // and so should the pieces behind it

    // Probe state. Set on the curl thread read by curl_open after.
    bool probed;
    bool stream_ok;

    // Changed on the curl thread while the reader waits for it.
    struct tail_request *beside;
    bool distant; // known since the first reply, the reader has its copy in s
    int opening_status; // of the first answer on an early connection

    // Only the reader uses these. On a distant server it keeps what it took
    // from the start, until that is more than the headers of a film.
    uint64_t read_pos; // behind the last byte out of the ring or the queue
    uint8_t *opening;
    size_t opening_size, opening_pos;
    size_t tail_pos;
    bool reading_tail;
    bool tail_failed; // once is enough, the server may always refuse it
    bool leaving; // a jump waits for the end of the first reply, under mtx

    // Shared state, protected by mtx.
    mp_mutex mtx;
    mp_cond cond;
    uint8_t *buffer;
    size_t buffer_size;
    size_t head, tail, count;
    bool paused;         // write callback paused due to a full buffer
    int range_head;      // oldest queued range
    int range_count;     // queued ranges, read or not
    uint64_t ordered_pos; // end of the contiguous published queue prefix
    uint64_t queued_bytes; // published queue bytes not yet consumed
    uint64_t queue_pos;  // next queue byte the consumer reads
    bool queue_open;     // the ring holds nothing before the queue
    bool consumer_waiting;
    int64_t next_consumer_cpu_ns;
    int consumer_cpu_slot; // index + 1, 0 unregistered; protected by state_lock
    int64_t consumer_wait_started_ns, consumer_wait_ns;
    int64_t gap_started_ns, gap_ns, hol_started_ns, hol_ns;
    uint64_t delivered_bytes, coalesced_wakeups, hol_events;
    bool copying;        // consumer is copying queue bytes unlocked
    bool copy_waiter;    // curl thread waits for that copy to finish
    bool service_pending; // consumer freed ring or range space
    bool stream_eof;     // producer has delivered all data
    int stream_error;    // negative mpv error, or zero
    atomic_bool aborted; // canceled by user (mp_cancel)
    struct mp_icy *icy;  // ICY metadata state, dormant until Icy-MetaInt seen
};

// Process-wide origin failures survive closing one core. Keys never leave
// this table; diagnostics use only numeric states and opaque stream IDs.
struct origin_state {
    char key[512];
    int64_t id, h2_until, h3_until, used;
    int connections;
    int64_t probe_ns, close_limit_ns;
    int busy; // tries left to see whether it was only busy, see busy_wait()
    bool h2_seen, h3_seen, h3_advertised;
    bool refused_opening;
};
static int detect_hw_aes(void);
static mp_static_mutex origin_lock = MP_STATIC_MUTEX_INITIALIZER;
static struct origin_state origins[64];
static int64_t next_origin_id;

static bool canonical_origin(const char *url, char *out, size_t size)
{
    CURLU *u = curl_url();
    char *scheme = NULL, *host = NULL, *port = NULL;
    bool ok = u && !curl_url_set(u, CURLUPART_URL, url, 0) &&
        !curl_url_get(u, CURLUPART_SCHEME, &scheme, 0) &&
        !curl_url_get(u, CURLUPART_HOST, &host, 0) &&
        !curl_url_get(u, CURLUPART_PORT, &port, CURLU_DEFAULT_PORT);
    if (ok) {
        for (char *p = scheme; *p; p++)
            *p = (*p >= 'A' && *p <= 'Z' ? *p + ('a' - 'A') : *p);
        for (char *p = host; *p; p++)
            *p = (*p >= 'A' && *p <= 'Z' ? *p + ('a' - 'A') : *p);
        ok = !strcmp(scheme, "http") || !strcmp(scheme, "https");
        if (ok)
            ok = snprintf(out, size, "%s://%s:%s", scheme, host, port) < size;
    }
    if (!ok && size)
        out[0] = 0;
    curl_free(scheme);
    curl_free(host);
    curl_free(port);
    curl_url_cleanup(u);
    return ok;
}

bool mp_curl_valid_origin(const char *origin)
{
    char canonical[512];
    if (!canonical_origin(origin, canonical, sizeof(canonical)))
        return false;
    // A host policy is an origin, never a URL bearing credentials or media.
    const char *authority = strstr(origin, "://");
    return authority && !strpbrk(authority + 3, "/?#@") && strlen(origin) < 512;
}

static int origin_limit(const char *key, int failed)
{
    if (!key[0])
        return 0;
    int64_t now = mp_time_ns();
    mp_mutex_lock(&origin_lock);
    int slot = 0;
    for (int n = 0; n < MP_ARRAY_SIZE(origins); n++) {
        if (!strcmp(origins[n].key, key)) {
            slot = n;
            break;
        }
        if (origins[n].used < origins[slot].used)
            slot = n;
    }
    struct origin_state *entry = &origins[slot];
    if (strcmp(entry->key, key)) {
        *entry = (struct origin_state){.id = ++next_origin_id};
        snprintf(entry->key, sizeof(entry->key), "%s", key);
    }
    entry->used = now;
    if (failed == 20)
        entry->h2_until = now + MP_TIME_S_TO_NS(600);
    if (failed == 30)
        entry->h3_until = now + MP_TIME_S_TO_NS(600);
    int limit = entry->h2_until > now ? 11 : entry->h3_until > now ? 20 : 0;
    mp_mutex_unlock(&origin_lock);
    return limit;
}

// Share confirmed connection limits, never the number of streams on a
// multiplexed socket. After a minute allow just one more connection.
// The version this film uses now. Its first request can have been answered by
// HTTP/2 before automatic, or a failure, moved the film to HTTP/1.1.
static int film_version(const struct priv *p)
{
    return (p->http_mode == 0 && p->auto_prefer_h1) || p->http_limit == 11
        ? 11 : p->primary_ref.http_version;
}

// Servers say 503 to one connection too many, but also to anyone while they are
// busy for a moment. Only another request beside the admitted ones can tell.
// It is sent soon, once more later, and the limit then stands as any other.
static int64_t busy_wait(int tries)
{
    return MP_TIME_S_TO_NS(tries > 1 ? 2 : 10);
}

static int origin_count(struct priv *p, int limit, int64_t now)
{
    if (!p->origin[0])
        return 0;
    int connections = 0;
    mp_mutex_lock(&origin_lock);
    for (int n = 0; n < MP_ARRAY_SIZE(origins); n++) {
        struct origin_state *entry = &origins[n];
        if (strcmp(entry->key, p->origin))
            continue;
        if (entry->close_limit_ns && now >= entry->close_limit_ns) {
            entry->connections = 0;
            entry->close_limit_ns = 0;
        }
        if (limit) {
            if (!entry->connections || entry->close_limit_ns)
                entry->close_limit_ns = p->close_limit_ns;
            if (!entry->connections || limit < entry->connections)
                entry->connections = limit;
            entry->busy = p->busy;
            entry->probe_ns = now + (p->busy ? busy_wait(p->busy)
                                             : MPMAX(MP_TIME_S_TO_NS(60), p->probe_wait_ns));
        } else if (entry->connections && !entry->busy && now >= entry->probe_ns &&
                   (entry->connections > 1 || !entry->close_limit_ns)) {
            // A single one it did not refuse in words holds until it expires:
            // from HTTP/2, which shares it, all requests would leave at once.
            entry->connections++;
            entry->probe_ns = now + MP_TIME_S_TO_NS(60);
        }
        connections = entry->connections;
        break;
    }
    mp_mutex_unlock(&origin_lock);
    return connections;
}

static int origin_connections(struct priv *p, int limit, int64_t now)
{
    return film_version(p) == 11 || p->split_h2 ? origin_count(p, limit, now) : 0;
}

static void origin_supported(const char *key, int version)
{
    origin_limit(key, 0);
    mp_mutex_lock(&origin_lock);
    for (int n = 0; n < MP_ARRAY_SIZE(origins); n++) {
        if (!strcmp(origins[n].key, key)) {
            origins[n].h2_seen |= version == 20;
            origins[n].h3_seen |= version == 30;
            break;
        }
    }
    mp_mutex_unlock(&origin_lock);
}

static void origin_record_h3_alt_svc(const char *key, bool advertised)
{
    if (!key || !key[0])
        return;
    origin_limit(key, 0);
    mp_mutex_lock(&origin_lock);
    for (int n = 0; n < MP_ARRAY_SIZE(origins); n++) {
        if (!strcmp(origins[n].key, key)) {
            origins[n].h3_advertised = advertised;
            break;
        }
    }
    mp_mutex_unlock(&origin_lock);
}

static bool origin_h3_state(const char *key, int64_t *cooldown_until_ns)
{
    bool advertised = false;
    if (cooldown_until_ns)
        *cooldown_until_ns = 0;
    if (!key || !key[0])
        return false;
    mp_mutex_lock(&origin_lock);
    for (int n = 0; n < MP_ARRAY_SIZE(origins); n++) {
        if (!strcmp(origins[n].key, key)) {
            advertised = origins[n].h3_advertised || origins[n].h3_seen;
            if (cooldown_until_ns)
                *cooldown_until_ns = origins[n].h3_until;
            break;
        }
    }
    mp_mutex_unlock(&origin_lock);
    return advertised;
}

// Check if Alt-Svc advertises same-authority HTTP/3 (h3=":port").
static bool parse_same_authority_h3(const char *alt_svc, const char *origin)
{
    if (!alt_svc || !alt_svc[0] || !origin || strncmp(origin, "https://", 8) != 0)
        return false;
    if (strcasecmp(alt_svc, "clear") == 0)
        return false;
    const char *port = strrchr(origin + 8, ':');
    if (!port || !port[1])
        return false;
    port++;
    char token[32];
    if (snprintf(token, sizeof(token), "h3=\":%s\"", port) >= (int)sizeof(token))
        return false;
    for (const char *s = alt_svc; *s; s++) {
        if (strncasecmp(s, token, strlen(token)) == 0) {
            if (s == alt_svc || s[-1] == ' ' || s[-1] == ',' || s[-1] == '\t')
                return true;
        }
    }
    return false;
}

static void snapshot_origins(struct mp_curl_metrics *metrics, int64_t now)
{
    mp_mutex_lock(&origin_lock);
    for (int n = 0; n < MP_ARRAY_SIZE(origins); n++) {
        const struct origin_state *origin = &origins[n];
        if (!origin->id)
            continue;
        metrics->origins[metrics->num_origins++] = (struct mp_curl_origin_metrics){
            .id = origin->id,
            .h2_state = origin->h2_until > now ? 2 : origin->h2_seen ? 1 : 0,
            .h3_state = origin->h3_until > now ? 2 : origin->h3_seen ? 1 : 0,
            .cooldown_ms = MPMAX(0, MPMAX(origin->h2_until, origin->h3_until) - now) / 1000000,
        };
    }
    mp_mutex_unlock(&origin_lock);
}

// Some libcurl builds rewrite shared backend strings on each query. The
// opener asks for protocols while the worker checks the TLS backend.
static mp_once capabilities_once = MP_STATIC_ONCE_INITIALIZER;
static struct mp_curl_capabilities capabilities;
static const char *const *supported_protocols;

#if defined(MP_CURL_QUIC_BATCHING) && MP_CURL_QUIC_BATCHING
// The build knows the library and the headers, not the kernel it runs on.
static bool kernel_batches_udp(void)
{
#if defined(__linux__)
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), on = 1;
    bool ok = fd >= 0 && !setsockopt(fd, IPPROTO_UDP, 104 /* UDP_GRO, Linux 5.0 */, &on, sizeof(on));
    if (fd >= 0)
        close(fd);
    return ok;
#else
    return true;
#endif
}
#endif

static void query_capabilities(void)
{
    const curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
    mp_require(v && v->protocols);
    supported_protocols = v->protocols;
    capabilities = (struct mp_curl_capabilities){
        .http2 = !!(v->features & CURL_VERSION_HTTP2),
        .http3 = !!(v->features & CURL_VERSION_HTTP3),
        .alt_svc = !!(v->features & CURL_VERSION_ALTSVC),
        // No public libcurl API proves backend GSO/GRO. Keep the automatic
        // H3 gate closed until the build supplies verified batching evidence.
#if defined(MP_CURL_QUIC_BATCHING) && MP_CURL_QUIC_BATCHING
        .quic_batching = kernel_batches_udp(),
#else
        .quic_batching = false,
#endif
        .hw_aes = detect_hw_aes(),
        .version = v->version_num,
        .tls_backend = v->ssl_version && strstr(v->ssl_version, "OpenSSL") ? "openssl"
            : v->ssl_version && strstr(v->ssl_version, "Schannel") ? "schannel"
            : v->ssl_version && strstr(v->ssl_version, "SecureTransport") ? "securetransport" : "other",
    };
}

void mp_curl_get_capabilities(struct mp_curl_capabilities *c)
{
    mp_exec_once(&capabilities_once, query_capabilities);
    *c = capabilities;
}

// libcurl's OpenSSL backend has a native CA store on Windows, and on Apple if
// it was built with SecTrust, which Nix's curl is not. Elsewhere the option adds nothing, and asking for it switches off libcurl's
// cache of the parsed CA file, so every new connection reads the whole bundle
// again. Other TLS backends take their system trust from this option.
static bool native_ca_store_helps(void)
{
#if defined(_WIN32)
    return true;
#else
    struct mp_curl_capabilities cap;
    mp_curl_get_capabilities(&cap);
    if (strcmp(cap.tls_backend, "openssl") != 0)
        return true;
#if defined(__APPLE__)
    const char *const *names = curl_version_info(CURLVERSION_NOW)->feature_names;
    for (int n = 0; names && names[n]; n++) {
        if (!strcmp(names[n], "AppleSecTrust"))
            return true;
    }
#endif
    return false;
#endif
}

// Everything libcurl compares before it lets a transfer use a connection
// another one opened: the proxy and the whole TLS configuration. A preconnect
// sets exactly what the stream after it will, or its connection goes unused.
static void apply_connection_identity(CURL *c, struct mpv_global *global,
                                      struct mp_network_opts *net, int hw_aes)
{
    // libcurl copies the strings. Never allocate on a stream here: talloc has
    // no locks, and while the curl thread sets up a stream's ranges, the
    // thread that opened it still allocates on the parent of its priv.
    void *tmp = talloc_new(NULL);
    if (hw_aes == 0)
        curl_easy_setopt(c, CURLOPT_TLS13_CIPHERS,
            "TLS_CHACHA20_POLY1305_SHA256:TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384");
    if (net->useragent && net->useragent[0])
        curl_easy_setopt(c, CURLOPT_USERAGENT, net->useragent);
    if (net->http_proxy && net->http_proxy[0])
        curl_easy_setopt(c, CURLOPT_PROXY, net->http_proxy);

    if (native_ca_store_helps())
        curl_easy_setopt(c, CURLOPT_SSL_OPTIONS, (long)CURLSSLOPT_NATIVE_CA);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, net->tls_verify ? 1L : 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, net->tls_verify ? 2L : 0L);
    if (net->tls_ca_file) {
        char *path = mp_get_user_path(tmp, global, net->tls_ca_file);
        curl_easy_setopt(c, CURLOPT_CAINFO, path);
    }
    if (net->tls_cert_file) {
        char *path = mp_get_user_path(tmp, global, net->tls_cert_file);
        curl_easy_setopt(c, CURLOPT_SSLCERT, path);
    }
    if (net->tls_key_file) {
        char *path = mp_get_user_path(tmp, global, net->tls_key_file);
        curl_easy_setopt(c, CURLOPT_SSLKEY, path);
    }
    talloc_free(tmp);
}

// The version a transfer to an origin starts with when nothing about its
// stream says otherwise. A preconnect has only this to go on.
static long base_http_version(const char *url, int limit)
{
    struct mp_curl_capabilities cap;
    mp_curl_get_capabilities(&cap);
    bool tls = !strncmp(url, "https://", 8);
    return !tls || limit == 11 || !cap.http2 ? CURL_HTTP_VERSION_1_1 : CURL_HTTP_VERSION_2TLS;
}

static bool apply_http_policy(struct priv *p, CURL *curl)
{
    bool tls = !strncmp(p->url, "https://", 8);
    struct mp_curl_capabilities cap;
    mp_curl_get_capabilities(&cap);
    int limit = origin_limit(p->origin, 0);
    if (p->http_limit && (!limit || p->http_limit < limit))
        limit = p->http_limit;
    bool want_h1 = base_http_version(p->url, limit) == CURL_HTTP_VERSION_1_1 || p->http_mode == 2
        || (p->http_mode == 0 && p->auto_prefer_h1);
    long version = want_h1 ? CURL_HTTP_VERSION_1_1 : CURL_HTTP_VERSION_2TLS;
    bool want_h3 = tls && !limit && cap.http3 && !p->udp_limited
        && (p->http_mode == 3 || (p->http_mode == 0 && p->auto_h3_active));
    if (want_h3)
        version = CURL_HTTP_VERSION_3;
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, version);
    // Only wait for ALPN multiplexing when actually using HTTP/2.
    // Parallel HTTP/1.1 sockets must connect concurrently without waiting.
    curl_easy_setopt(curl, CURLOPT_PIPEWAIT, version == CURL_HTTP_VERSION_2TLS && !p->split_h2 ? 1L : 0L);
    return version == CURL_HTTP_VERSION_3;
}

static void retire_stale_batch(struct curl_handle_ref *ref);

static bool downgrade_http(struct priv *p, struct curl_handle_ref *ref,
                           struct range_desc *range, CURLcode code)
{
    bool transport_error = code == CURLE_RECV_ERROR || code == CURLE_SEND_ERROR ||
        code == CURLE_PARTIAL_FILE || code == CURLE_GOT_NOTHING ||
        code == CURLE_OPERATION_TIMEDOUT;
    int failed = (code == CURLE_HTTP3 || code == CURLE_QUIC_CONNECT_ERROR) ? 30
        : (code == CURLE_HTTP2 || code == CURLE_HTTP2_STREAM) ? 20
        : transport_error && ref->http_version >= 20 ? ref->http_version
        : ref->requested_h3 && (code == CURLE_COULDNT_CONNECT || code == CURLE_SSL_CONNECT_ERROR) ? 30 : 0;
    if (!failed || (p->http_limit && p->http_limit < failed))
        return false;
    // One broken multiplexed connection can fail a whole batch. Only a
    // repeat on a new connection for the same hole is protocol evidence.
    if (failed == 20) {
        retire_stale_batch(ref);
        bool *retry = range ? &range->retry_h2 : &p->primary_retry_h2;
        if (code != CURLE_HTTP2 && !*retry) {
            *retry = true;
            // An opening has no seekable stream yet. Retry it directly.
            // Other holes go through the ordinary backoff and PIPEWAIT.
            return !p->probed;
        }
    }
    char *effective = NULL;
    char origin[512];
    curl_easy_getinfo(ref->handle, CURLINFO_EFFECTIVE_URL, &effective);
    if (effective && canonical_origin(effective, origin, sizeof(origin)))
        origin_limit(origin, failed);
    origin_limit(p->origin, failed);
    p->http_limit = failed == 30 ? 20 : 11;
    if (failed == 30) {
        p->auto_h3_active = false;
    } else {
        p->split_h2 = false;
        p->pool_transition = true;
        p->generation++;
        p->transitioning = p->learning_active;
    }
    p->http_fallbacks++;
    ref->fresh_connection = true;
    p->last_reason = failed == 30 ? 37 : 38;
    return true;
}

// Curl thread

struct seek_request {
    struct priv *p;
    int64_t pos;
    uint64_t jump;
};

static bool init_primary(struct priv *p);
static void reset_phase(struct priv *p, int64_t now);
static void start_request(struct priv *p);
static struct curl_slist *build_header_list(struct priv *p, bool original);
static void apply_request_origin(struct priv *p, CURL *c, struct curl_slist *headers);
static void on_done(struct priv *p, CURLcode code);
static void start_dynamic(struct priv *p);
static void resume_network(struct curl_ctx *ctx, int64_t now);
static bool ask_anew(struct curl_handle_ref *ref);
static void check_dynamic_eof(struct priv *p);
static bool ask_silent_anew(struct priv *p, int64_t now);
static void fill_dynamic(struct priv *p);
static void open_queue(struct priv *p);
static void apply_playback_state(struct curl_ctx *ctx);
static void stop_dynamic(struct priv *p);
static void on_dynamic_done(struct dynamic_request *request, CURLcode code);
static void fallback_dynamic(struct priv *p);
static void refresh_link(struct priv *p);
static void request_failed(struct priv *p, int error);
static bool select_stream_pool(struct priv *p);
static void check_connections(struct priv *p);
static void withdraw_limit(struct curl_ctx *ctx, const char *origin);
static void update_adaptation(struct priv *p);
static bool connection_idle(struct priv *p, int64_t now);
static void clear_warm_requests(struct priv *p, int64_t now);
static bool retain_warm_request(struct dynamic_request *request);
static void fail_tail(struct priv *p);
static void warm_opening(struct priv *p);
static bool opening_refused(struct priv *p, bool remember);
static void rescue_primary(struct priv *p, int64_t now);
static void look_at_connects(struct priv *p, int64_t now);
static void rescue_stalled_range(struct priv *p, int64_t now);
static uint64_t next_connection(struct priv *p);
static uint64_t next_flight(struct priv *p, int64_t now, int64_t rtt, int lanes,
                            uint64_t *sum, const struct mp_curl_flight **idle);
static void leave_unanswered_connections(struct priv *p, int64_t now);
static void release_queued_connections(struct priv *p, int64_t now);
static void inspect_tcp_sockets(const struct priv *p, double *out_rtt_ms,
                                uint64_t *out_rcv_wnd, int *out_tcp_conns);
static double shortest_rtt_ms(const struct priv *p);
#if HAVE_SOCKET_PROBES
#endif
// All shared queue observations require p->mtx. A gap may exist while the
// consumer still has a readable prefix; only its demanded-empty subset is HOL.
static uint64_t stream_readable(struct priv *p)
{
    return p->count + (p->queue_open ? p->ordered_pos - p->queue_pos : 0);
}

static uint64_t stream_reorder(struct priv *p)
{
    uint64_t bytes = p->queued_bytes ? p->queued_bytes - (p->ordered_pos - p->queue_pos) : 0;
    // Without a strong validator the leading range's received prefix is
    // deliberately hidden until completion, not reordered behind a gap.
    if (!p->validator) {
        for (int n = 0; n < p->range_count; n++) {
            const struct range_desc *range = &p->ranges[(p->range_head + n) % p->num_ranges];
            if (range->end <= p->ordered_pos)
                continue;
            if (range->start <= p->ordered_pos)
                bytes -= range->retained - range->published;
            break;
        }
    }
    return bytes;
}

static void update_gap(struct priv *p, int64_t now)
{
    bool gap = stream_reorder(p) > 0;
    bool hol = gap && p->consumer_waiting && !stream_readable(p);
    if (gap == !!p->gap_started_ns && hol == !!p->hol_started_ns)
        return;
    if (!now)
        now = mp_time_ns();
    // Receipt timestamps precede mutex acquisition: a reader may have
    // entered its wait meanwhile. Never close an interval before it began.
    now = MPMAX(now, MPMAX(p->consumer_wait_started_ns, MPMAX(p->gap_started_ns, p->hol_started_ns)));
    if (gap && !p->gap_started_ns)
        p->gap_started_ns = now;
    if (!gap && p->gap_started_ns) {
        p->gap_ns += now - p->gap_started_ns;
        p->gap_started_ns = 0;
    }
    if (hol && !p->hol_started_ns) {
        p->hol_started_ns = now;
        p->hol_events++;
    }
    if (!hol && p->hol_started_ns) {
        p->hol_ns += now - p->hol_started_ns;
        p->hol_started_ns = 0;
    }
}

static int protocol_index(int version)
{
    return version == 11 ? 0 : version == 20 ? 1 : version == 30 ? 2 : 3;
}

static void inherit_preconnect(struct curl_handle_ref *ref);

// Zero is unknown.
static double shorter(double a, double b)
{
    return a > 0 && b > 0 ? MPMIN(a, b) : MPMAX(a, b);
}

// A connection gets its path number within half a second. Until then it counts.
static bool elsewhere(const struct priv *p, const struct curl_socket_info *socket)
{
    return p->path && socket->path && socket->path != p->path;
}

// What was shortest on another path says nothing about this one.
static void follow_path(struct priv *p, const struct curl_socket_info *socket)
{
    if (!socket->path || socket->generation <= p->connection)
        return;
    if (p->path && socket->path != p->path) {
        p->least_ttfb_ms = p->least_ttfb_before_ms = p->answers = 0;
        p->body_rate = 0;
        p->range_grant = 0;
        p->heavy_path = p->nearby = false;
    }
    p->path = socket->path;
    p->connection = socket->generation;
}

// A multiplexed connection is only as idle as its busiest stream.
static enum mp_curl_idle idle_reason(struct curl_ctx *ctx, int64_t connection, int64_t now)
{
    enum mp_curl_idle reason = MP_CURL_CLOSED;
    int requests = 0;
    for (struct curl_handle_ref *ref = ctx->handles; ref; ref = ref->next) {
        if (ref->connection_id != connection)
            continue;
        requests++;
        reason = MPMIN(reason, ref->kind == CURL_HANDLE_WARM ? MP_CURL_BETWEEN_REQUESTS
            : ref->kind == CURL_HANDLE_PRIMARY && ref->p->paused
                ? (ref->http_version == 20 ? MP_CURL_PAUSED_HTTP2 : MP_CURL_PAUSED_FULL)
            : !ref->first_byte_ns ? MP_CURL_AWAITING_HEADERS
            : now - ref->last_progress_ns >= RATE_BUCKET_NS ? MP_CURL_GAP : MP_CURL_READING);
    }
    if (requests)
        return reason;
    // No request is out. Either the next one waits for the reader to make
    // room, or there is nothing to ask for. A queue that is full because a
    // range is missing at its head is not the reader's doing.
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        if (!p->ring_waiting)
            continue;
        mp_mutex_lock(&p->mtx);
        bool unread = stream_readable(p) >= p->segment_size;
        mp_mutex_unlock(&p->mtx);
        if (unread)
            return MP_CURL_PAUSED_FULL;
    }
    return MP_CURL_BETWEEN_REQUESTS;
}

// Before the first byte only libcurl knows which connection it took.
static void identify_connection(struct curl_handle_ref *ref)
{
    curl_off_t id = -1;
    curl_easy_getinfo(ref->handle, CURLINFO_CONN_ID, &id);
    ref->connection_id = id >= 0 ? (ref->pool_id << 32) | (id + 1) : 0;
    if (!ref->connection_id || !ref->expected_id)
        return;
    // Its piece was measured for another one.
    if (ref->connection_id != ref->expected_id)
        MP_VERBOSE(ref->p, "request took connection %d, expected %d\n",
                   (int)(ref->connection_id & 0xffffffff), (int)(ref->expected_id & 0xffffffff));
    ref->expected_id = 0;
}

static void refresh_handle(struct curl_handle_ref *ref)
{
    long version = CURL_HTTP_VERSION_NONE;
    curl_socket_t fd = CURL_SOCKET_BAD;
    identify_connection(ref);
    curl_easy_getinfo(ref->handle, CURLINFO_HTTP_VERSION, &version);
    curl_easy_getinfo(ref->handle, CURLINFO_ACTIVESOCKET, &fd);
#if HAVE_SOCKET_PROBES
    long local_port = 0, peer_port = 0;
    char *local_ip = NULL, *peer_ip = NULL;
    uint8_t local_address[16], peer_address[16];
    int family = 0;
    curl_easy_getinfo(ref->handle, CURLINFO_LOCAL_PORT, &local_port);
    curl_easy_getinfo(ref->handle, CURLINFO_PRIMARY_PORT, &peer_port);
    curl_easy_getinfo(ref->handle, CURLINFO_LOCAL_IP, &local_ip);
    curl_easy_getinfo(ref->handle, CURLINFO_PRIMARY_IP, &peer_ip);
    if (local_ip && peer_ip) {
        if (inet_pton(AF_INET, local_ip, local_address) == 1 && inet_pton(AF_INET, peer_ip, peer_address) == 1)
            family = AF_INET;
        else if (inet_pton(AF_INET6, local_ip, local_address) == 1 && inet_pton(AF_INET6, peer_ip, peer_address) == 1)
            family = AF_INET6;
    }
#endif
    ref->http_version = version == CURL_HTTP_VERSION_1_0 ? 10
        : version == CURL_HTTP_VERSION_1_1               ? 11
        : version == CURL_HTTP_VERSION_2_0               ? 20
        : version == CURL_HTTP_VERSION_3                 ? 30
                                                         : 0;
    if (ref->kind == CURL_HANDLE_PRIMARY && ref->http_version > 0 && ref->http_version < 30) {
        long connects = 0, redirects = 0;
        curl_off_t connected = 0, resolved = 0;
        curl_easy_getinfo(ref->handle, CURLINFO_NUM_CONNECTS, &connects);
        curl_easy_getinfo(ref->handle, CURLINFO_REDIRECT_COUNT, &redirects);
        if (connects > 0 && !redirects &&
            curl_easy_getinfo(ref->handle, CURLINFO_CONNECT_TIME_T, &connected) == CURLE_OK &&
            curl_easy_getinfo(ref->handle, CURLINFO_NAMELOOKUP_TIME_T, &resolved) == CURLE_OK &&
            connected > resolved)
        {
            ref->p->connect_rtt_ms = (connected - resolved) / 1000.0;
        }
        if (!connects)
            inherit_preconnect(ref);
    }
    if (ref->http_version) {
        char *effective = NULL;
        char origin[512];
        curl_easy_getinfo(ref->handle, CURLINFO_EFFECTIVE_URL, &effective);
        if (effective && canonical_origin(effective, origin, sizeof(origin)))
            origin_supported(origin, ref->http_version);
    }
    // Until curl has chosen one it still names the addresses of the handle's
    // last connection, which another request may be using by then.
    if (!ref->connection_id)
        return;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *socket = &ref->p->ctx->sockets[n];
        bool matches = fd != CURL_SOCKET_BAD && socket->fd == fd;
#if HAVE_SOCKET_PROBES
        int address_size = family == AF_INET ? 4 : 16;
        matches |= family && socket->endpoints_valid && socket->family == family && socket->local_port == local_port
            && socket->peer_port == peer_port && memcmp(socket->local_address, local_address, address_size) == 0
            && memcmp(socket->peer_address, peer_address, address_size) == 0;
#endif
        if (socket->fd != CURL_SOCKET_BAD && matches) {
            // A metrics snapshot between requests and response headers
            // must not erase the protocol of a reused connection.
            if (ref->http_version || socket->connection_id != ref->connection_id)
                socket->http_version = ref->http_version;
            socket->connection_id = ref->connection_id;
            ref->socket = socket;
#if HAVE_SOCKET_PROBES
            if (socket->tcp && socket->state.rtt_us <= 0)
                mp_curl_read_tcp(socket->fd, &socket->state);
#endif
            follow_path(ref->p, socket);
            break;
        }
    }
}

static int64_t rate_current(struct curl_rate *rate, int64_t now)
{
    int64_t bucket = now / RATE_BUCKET_NS;
    uint64_t bytes = 0;
    // Four complete 250ms buckets form an exact wall-clock second. Never
    // divide a callback burst by a near-zero interval, including at startup.
    for (int n = 0; n < RATE_BUCKETS; n++) {
        int64_t age = bucket - rate->bucket_id[n];
        if (age >= 1 && age <= 4)
            bytes += rate->bucket_bytes[n];
    }
    if (rate->started_ns && now - rate->started_ns >= MP_TIME_S_TO_NS(1))
        rate->peak = MPMAX(rate->peak, bytes);
    return bytes;
}

static void rate_start(struct curl_rate *rate, int64_t now)
{
    if (!rate->started_ns)
        rate->started_ns = now;
    if (rate->users)
        rate->active_ns += rate->users * (now - rate->active_started_ns);
    rate->users++;
    rate->active_started_ns = now;
}

static void rate_stop(struct curl_rate *rate, int64_t now)
{
    mp_assert(rate->users > 0);
    rate->active_ns += rate->users * (now - rate->active_started_ns);
    rate->users--;
    rate->active_started_ns = now;
}

static void begin_ring_wait(struct priv *p, int64_t now)
{
    if (!p->ring_waiting) {
        p->ring_waiting = true;
        rate_start(&p->ctx->ring_wait, now);
    }
}

static void end_ring_wait(struct priv *p)
{
    if (p->ring_waiting) {
        p->ring_waiting = false;
        rate_stop(&p->ctx->ring_wait, mp_time_ns());
    }
}

static void rate_add(struct curl_rate *rate, size_t bytes, int64_t now)
{
    int64_t bucket = now / RATE_BUCKET_NS;
    int index = bucket % RATE_BUCKETS;
    if (rate->bucket_id[index] != bucket) {
        rate->bucket_id[index] = bucket;
        rate->bucket_bytes[index] = 0;
    }
    rate->bucket_bytes[index] += bytes;
    rate->bytes += bytes;
}

static int64_t learning_time(struct curl_ctx *ctx, int64_t now)
{
    return now - ctx->paused_ns -
        (ctx->playback_paused ? now - ctx->pause_started_ns : 0);
}

static void learning_tick(struct priv *p, int64_t now)
{
    int64_t clock = learning_time(p->ctx, now);
    if (p->learning_updated_ns && !p->transitioning && !p->startup &&
        p->learning_active > (p->paused ? 1 : 0))
    {
        p->phase_active_ns += clock - p->learning_updated_ns;
    }
    p->learning_updated_ns = clock;
}

static void begin_measurement(struct curl_handle_ref *ref)
{
    struct priv *p = ref->p;
    int64_t now = mp_time_ns();
    learning_tick(p, now);
    p->learning_active++;
    ref->started_ns = now;
    ref->first_byte_ns = 0;
    ref->received = 0;
    ref->last_progress_ns = now;
    ref->blocked = false;
    ref->pause_serial = p->ctx->pause_serial;
    ref->generation = p->generation;
    rate_start(&p->ctx->traffic, now);
    rate_start(&p->ctx->lanes[ref->lane], now);
}

static void end_measurement(struct curl_handle_ref *ref, bool succeeded)
{
    struct priv *p = ref->p;
    struct curl_ctx *ctx = p->ctx;
    int64_t now = mp_time_ns();
    learning_tick(p, now);
    p->learning_active--;
    if (ref->generation != p->generation) {
        mp_assert(p->transitioning > 0);
        p->transitioning--;
    }
    rate_stop(&ctx->traffic, now);
    rate_stop(&ctx->lanes[ref->lane], now);
    // Capacity includes setup, TTFB and server stalls, but a deliberately
    // paused request is not evidence of low server capacity.
    bool measured = succeeded && !ref->blocked && !ctx->background_network && !ctx->playback_paused &&
        ref->pause_serial == ctx->pause_serial && ref->received && now > ref->started_ns;
    int64_t rate = measured ? ref->received / MP_TIME_NS_TO_S(now - ref->started_ns) : 0;
    // A trial can start while this reply is in flight. The connection
    // still delivered at this rate, even if neither phase can claim it.
    if (ref->socket && ref->socket->connection_id == ref->connection_id)
        ref->socket->last_rate = rate;
    if (measured && ref->generation == p->generation) {
        int lane = ref->lane;
        if (ctx->stream_id == p->stream_id) {
            ctx->lane_capacity[lane] = ctx->lane_samples[lane]
                ? (ctx->lane_capacity[lane] * 3 + rate) / 4 : rate;
            ctx->lane_samples[lane]++;
        }
        if (ref->first_byte_ns) {
            double latency = MP_TIME_NS_TO_S(
                ref->first_byte_ns - ref->started_ns) * 1000;
            p->ttfb_ms = p->ttfb_ms > 0 ? p->ttfb_ms * 0.75 + latency * 0.25 : latency;
            if (!ref->socket || !elsewhere(p, ref->socket)) {
                // Behind the same address may be a cache that holds only the start.
                if (++p->answers > 64) {
                    p->least_ttfb_before_ms = p->least_ttfb_ms;
                    p->least_ttfb_ms = 0;
                    p->answers = 1;
                }
                p->least_ttfb_ms = shorter(p->least_ttfb_ms, latency);
                double body = MP_TIME_NS_TO_S(ref->last_progress_ns - ref->first_byte_ns);
                p->body_rate = ref->received / MPMAX(body, 1e-6);
            }
            if (ctx->stream_id == p->stream_id)
                ctx->ttfb_ms = p->ttfb_ms;
        }
        p->phase_completed++;
    } else if (ref->generation == p->generation &&
               !(succeeded && ref->blocked && !ctx->background_network))
    {
        // Requests left over from before a phase change finish unmeasured;
        // only this phase's own requests can disqualify it. One that waited
        // for a full ring is not capacity evidence, but a full ring is what
        // a settled stream looks like, not a reason to distrust the phase.
        if (ref->kind == CURL_HANDLE_DYNAMIC && !((struct dynamic_request *)ref)->range) {
            p->phase_raced = true; // the other one finished the piece
        } else {
            p->phase_blocked = true;
        }
    }
}

static void limit_lanes(struct priv *p, int limit, int64_t now)
{
    if (p->lane_limit == p->opts->parallel_requests)
        p->recover_requests = p->selected_requests;
    // A refusal of one socket in the new group ends the whole step.
    if (p->before_widen >= 16 && p->selected_requests > p->before_widen)
        limit = MPMIN(limit, p->before_widen);
    p->before_widen = 0;
    p->lane_limit = MPCLAMP(limit, 1, p->lane_limit);
    p->selected_requests = MPMIN(p->selected_requests, p->lane_limit);
    p->probe_wait_ns = mp_curl_probe_wait(p->probe_wait_ns, p->lane_probed, p->probe_held);
    if (p->probe_held)
        p->queued_connections = 0;
    p->lane_probed = p->probe_held = false;
    p->recover_lane_ns = now + p->probe_wait_ns;
    if (p->ctx->stream_id == p->stream_id)
        p->ctx->selected_requests = p->selected_requests;
    p->phase_invalid = true;
}

// Begin with what the origin taught, and share the time of its next attempt.
static void follow_origin_limit(struct priv *p, int64_t now)
{
    int connections = origin_connections(p, 0, now);
    if (!connections || connections >= p->lane_limit)
        return;
    limit_lanes(p, connections, now);
    mp_mutex_lock(&origin_lock);
    for (int n = 0; n < MP_ARRAY_SIZE(origins); n++) {
        if (!strcmp(origins[n].key, p->origin)) {
            p->recover_lane_ns = origins[n].probe_ns;
            p->close_limit_ns = origins[n].close_limit_ns;
            p->busy = origins[n].busy;
            p->busy_lanes = connections;
            if (p->busy)
                p->recover_lane_ns = now + busy_wait(p->busy);
        }
    }
    mp_mutex_unlock(&origin_lock);
}

// A network or a server that was away refuses every connection, which says
// nothing about how many it admits. Without this each lost lane would take
// a minute to return, and only behind a cache that one lane cannot fill.
static void forget_outage(struct priv *p, int64_t now)
{
    struct server_retry *retry = &p->retry;
    if (!retry->refusal_ns || retry->peer_served || retry->limited)
        return;
    bool proven = retry->outage;
    retry->refusal_ns = 0;
    retry->outage = false;
    // Refused again at once: then it was a limit after all, unless even the
    // last connection failed again.
    if (!proven && p->restored_ns && now - p->restored_ns < MP_TIME_S_TO_NS(10)) {
        origin_connections(p, p->lane_limit, now);
        return;
    }
    p->restored_ns = now;
    p->probe_wait_ns = 0;
    p->lane_probed = p->probe_held = false;
    p->lane_limit = retry->lanes;
    if (p->lane_limit == p->opts->parallel_requests)
        p->close_limit_ns = p->recover_lane_ns = 0;
    p->selected_requests = retry->requests;
    if (p->ctx->stream_id == p->stream_id)
        p->ctx->selected_requests = p->selected_requests;
    p->phase_invalid = true;
    MP_VERBOSE(p, "back after an outage, %d requests\n", p->selected_requests);
}

// None of the separate connections delivered a byte, but the one from before
// them did. It may still be open, and it is then the only one the server lets
// in. Ask there, alone. The answer also tells a limit from an outage.
static bool only_first_served(struct priv *p)
{
    return (p->auto_prefer_h1 || p->split_h2 || p->auto_h3_active) &&
           p->pool != p->ctx->multi && (p->serving_connection >> 32) == 1 &&
           !p->pool_transition && !p->transitioning;
}

static void rejoin_first_connection(struct priv *p, int64_t now)
{
    if (!only_first_served(p) || p->learning_active)
        return;
    struct server_retry *retry = &p->retry;
    if (!retry->refusal_ns) {
        retry->refusal_ns = retry->first_close_ns = now;
        retry->lanes = p->lane_limit;
        retry->requests = p->selected_requests;
        retry->served_before_close = p->served_ranges;
        retry->closes_only = true;
    }
    retry->outage = true;
    if (p->lane_limit == p->opts->parallel_requests || p->close_limit_ns)
        p->close_limit_ns = now + MP_TIME_S_TO_NS(180);
    limit_lanes(p, 1, now);
    p->auto_prefer_h1 = p->split_h2 = p->auto_h3_active = false;
    select_stream_pool(p);
    for (int n = 0; n < p->num_requests; n++)
        p->requests[n].ref.fresh_connection = false;
    p->rejoined = p->serving_connection;
    MP_VERBOSE(p, "no separate connection served, back to the first one\n");
}

static void retry_succeeded(struct priv *p, bool *pending)
{
    if (*pending) {
        *pending = false;
        p->retry.pending--;
        if (p->rejoined) {
            // Opened before the others failed and still there: the line was
            // never gone, so the server refused them.
            if (p->rejoined == p->serving_connection) {
                p->retry.refusal_ns = 0;
                p->retry.outage = false;
                origin_count(p, 1, mp_time_ns());
                // Not from within a callback of curl. A server can also answer
                // the check and then none of the film's requests.
                p->check_due = p->unanswered &&
                    (!p->checked_ns || mp_time_ns() - p->checked_ns > MP_TIME_S_TO_NS(180));
                // Requests can share this one.
                if (p->primary_ref.http_version >= 20) {
                    p->lane_limit = p->retry.lanes;
                    p->selected_requests = p->retry.requests;
                    p->close_limit_ns = p->recover_lane_ns = 0;
                }
            }
            p->rejoined = 0;
            p->unanswered = false;
        }
        forget_outage(p, mp_time_ns());
        // A 403 can also mean this link has expired. Only teach other
        // streams once the rejected bytes arrive on the same link.
        if (!p->retry.pending && p->retry.refusal_ns) {
            if (p->retry.peer_served) {
                int64_t now = mp_time_ns();
                // Refused once more, or for the first time. A closed
                // connection ends the tries: it may be the one in use.
                p->busy = !p->retry.busy_only ? 0 : p->busy ? p->busy - 1 : 2;
                p->close_limit_ns = p->busy ? now + MP_TIME_S_TO_NS(180)
                                  : p->retry.closes_only ? p->close_limit_ns : 0;
                p->busy_lanes = p->lane_limit;
                if (p->busy)
                    p->recover_lane_ns = now + busy_wait(p->busy);
                origin_connections(p, p->lane_limit, now);
            }
            p->retry.refusal_ns = 0;
            p->retry.peer_served = false;
        }
        if (!p->retry.pending) {
            p->retry.limited = p->retry.outage = false;
            // Ranges can become pending without a failure. An expired
            // deadline from this outage must not end the film then.
            p->retry.deadline_ns = 0;
        }
    }
}

static int64_t round_trip(const struct priv *p, const struct curl_socket_info *socket)
{
    int64_t rtt = socket->state.link.base_delay_us * 1000;
    return rtt > 0 ? rtt : MP_TIME_MS_TO_NS(MPMAX(1, p->connect_rtt_ms));
}

static void record_flight(struct curl_handle_ref *ref, int64_t now, size_t bytes)
{
    struct curl_socket_info *socket = ref->socket;
    if (!socket || socket->connection_id != ref->connection_id)
        return;
    socket->body_bytes += bytes;
    mp_curl_flight_add(&socket->flight, now, round_trip(ref->p, socket), bytes);
}

// One more than were let in while the server was busy: that time is over.
static void admitted_beside_others(struct curl_handle_ref *ref)
{
    struct priv *p = ref->p;
    int beside = 0;
    for (int n = 0; n < p->num_requests; n++) {
        struct curl_handle_ref *other = &p->requests[n].ref;
        beside += other != ref && other->pool && other->first_byte_ns;
    }
    if (beside < p->busy_lanes || p->retry.refusal_ns)
        return;
    p->busy = 0;
    withdraw_limit(p->ctx, p->origin);
}

static int64_t record_received_bytes(struct curl_handle_ref *ref, size_t bytes)
{
    int64_t now = mp_time_ns();
    struct priv *p = ref->p;
    if (!ref->first_byte_ns) {
        refresh_handle(ref);
        ref->first_byte_ns = now;
        if (p->reconnected == ref->handle)
            p->reconnected = NULL;
        if (p->busy)
            admitted_beside_others(ref);
        if (ref->connection_id && (ref->pool_id != (p->serving_connection >> 32) ||
                                   ref->connection_id > p->serving_connection)) {
            char *local = NULL;
            curl_easy_getinfo(ref->handle, CURLINFO_LOCAL_IP, &local);
            if (local && local[0]) {
                if (p->serving_local[0] && strcmp(p->serving_local, local)) {
                    // The old sockets may have closed during the handshake.
                    // Bytes from here cannot confirm a refusal over there.
                    if (p->retry.refusal_ns && p->retry.closes_only) {
                        p->retry.peer_served = false;
                        p->retry.outage = true;
                        forget_outage(p, now);
                    }
                    p->controller.refill_floor = p->controller.preferred = 0;
                    p->controller.line_rate = 0;
                    p->ctx->path_changed = true;
                }
                snprintf(p->serving_local, sizeof(p->serving_local), "%s", local);
                p->serving_connection = ref->connection_id;
            }
        }
    }
    p->last_body_ns = now;
    if (ref->started_ns <= p->retry.refusal_ns)
        p->retry.peer_served = true;
    ref->received += bytes;
    record_flight(ref, now, bytes);
    if (ref->http_version) {
        if (ref->p->phase_http && ref->p->phase_http != ref->http_version)
            ref->p->phase_invalid = true;
        ref->p->phase_http = ref->http_version;
        ref->p->evidence_http = ref->http_version;
    }
    ref->last_progress_ns = now;
    rate_add(&ref->p->ctx->traffic, bytes, now);
    rate_add(&ref->p->ctx->lanes[ref->lane], bytes, now);
    return now;
}

static CURL *setup_curl(struct curl_handle_ref *ref);

static int warm_requests(struct priv *p)
{
    int count = 0;
    for (struct warm_request *w = p->ctx->warm; w; w = w->next)
        count += w->ref.p == p;
    return count;
}

static int spare_connections(struct priv *p)
{
    if (p->requests_before_refusal || p->lane_limit < p->opts->parallel_requests ||
        p->retry.pending || p->retry.resume_ns)
        return 0;
    int spares = p->opts->spare_connections;
    return MPMIN(spares < 0 ? p->lane_limit : spares, p->lane_limit - 1);
}

// All media transfers, including suffix retries, seeks and redirected opens,
// enter the multi here. The attached pool is the only active flag.
static CURLMcode start_transfer(struct curl_handle_ref *ref)
{
    struct priv *p = ref->p;
    struct curl_ctx *ctx = p->ctx;
    mp_assert(!ref->pool);
    ref->requested_h3 = apply_http_policy(p, ref->handle);
    // MAXCONNECTS counts active and idle connections in the whole pool.
    // Leave a shared core alone. This never initiates a speculative GET.
    // Set it every time. A limit that has been lifted must not go on
    // closing a connection after each reply.
    long connections = 64;
    if ((p->opts->spare_connections >= 0 || p->lane_limit < p->opts->parallel_requests) &&
        atomic_load_explicit(&ctx->active_streams, memory_order_relaxed) <= 1)
    {
        int active = !p->split_h2 && film_version(p) >= 20 ? 1 : p->selected_requests;
        connections = MPMAX(1, MPMIN(active + spare_connections(p), p->lane_limit));
        for (struct preconnect *pre = ctx->preconnects; pre; pre = pre->next)
            connections += pre->check;
    }
    curl_multi_setopt(p->pool, CURLMOPT_MAXCONNECTS, connections);
    curl_easy_setopt(ref->handle, CURLOPT_FRESH_CONNECT, (long)ref->fresh_connection);
    ref->fresh_connection = false;
    ref->doubt_ns = 0;
    ref->asked_anew = false;
    CURLMcode result = curl_multi_add_handle(p->pool, ref->handle);
    if (result != CURLM_OK)
        return result;
    ref->home_denied = false;
    ref->pool = p->pool;
    ref->pool_id = p->pool_id;
    ref->connection_id = 0;
    ref->socket = NULL;
    ref->http_version = 0;
    ref->next = ctx->handles;
    ctx->handles = ref;

    if (ref->kind != CURL_HANDLE_WARM)
        begin_measurement(ref);
    ctx->started_requests++;
    ctx->idle_since_ns = 0;
    ctx->active_requests++;
    ctx->peak_active_requests = MPMAX(ctx->peak_active_requests, ctx->active_requests);
    return CURLM_OK;
}

static void detach_transfer(struct curl_handle_ref *ref, bool succeeded)
{
    struct curl_ctx *ctx = ref->p->ctx;
    mp_assert(ref->pool);
    curl_multi_remove_handle(ref->pool, ref->handle);
    ref->pool = NULL;
    struct curl_handle_ref **link = &ctx->handles;
    while (*link && *link != ref)
        link = &(*link)->next;
    mp_assert(*link && ctx->active_requests > 0);
    *link = ref->next;
    ctx->active_requests--;
    if (ref->kind != CURL_HANDLE_WARM)
        end_measurement(ref, succeeded);
}

// Ends a request whose reply is still coming. That closes an HTTP/1.1
// connection, but libcurl keeps the socket until TLS has said goodbye.
static void cut_transfer(struct curl_handle_ref *ref)
{
    if (ref->connection_id && ref->http_version == 11 && ref->socket &&
        ref->socket->connection_id == ref->connection_id)
        ref->socket->cut = true;
    detach_transfer(ref, false);
}

static void finish_curl_request(struct curl_ctx *ctx, bool succeeded)
{
    ctx->finished_requests++;
    if (!succeeded)
        ctx->failed_requests++;
}

// Caller holds state_lock. Retiring an identity preserves lifetime CPU while
// freeing its slot; OS thread-ID reuse never joins unrelated CPU clocks.
static void release_consumer_cpu(struct priv *p)
{
    if (!p->consumer_cpu_slot)
        return;
    struct curl_ctx *ctx = p->ctx;
    struct curl_consumer_cpu *sample = &ctx->consumer_cpu[p->consumer_cpu_slot - 1];
    p->consumer_cpu_slot = 0;
    mp_assert(sample->users > 0);
    if (--sample->users == 0) {
        ctx->retired_consumer_cpu_ns += sample->total_ns;
        ctx->consumer_cpu_incomplete |= !sample->valid;
        *sample = (struct curl_consumer_cpu) { 0 };
    }
}

// One normal and at most one isolated profile pool share one worker/wait.
// A third live profile defers; it never steals another stream's connections.
static bool pool_has_handles(struct curl_ctx *ctx, CURLM *pool)
{
    for (struct curl_handle_ref *ref = ctx->handles; ref; ref = ref->next) {
        if (ref->pool == pool)
            return true;
    }
    return false;
}

static CURLM *new_pool(void)
{
    CURLM *pool = curl_multi_init();
    // Allow outstanding resolver threads to finish on their own. Retiring
    // a trial pool runs on the same worker that must serve the next seek.
    if (pool)
        curl_multi_setopt(pool, CURLMOPT_QUICK_EXIT, 1L);
    return pool;
}

static void retire_trial_pool(struct curl_ctx *ctx)
{
    if (!ctx->trial || ctx->trial_users || ctx->in_completions || pool_has_handles(ctx, ctx->trial))
        return;
    curl_multi_cleanup(ctx->trial);
    ctx->trial = NULL;
}

static bool select_stream_pool(struct priv *p)
{
    struct curl_ctx *ctx = p->ctx;
    int http_mode = p->opts->http_mode;
    int effective_http_mode = (http_mode == 0 && p->auto_h3_active) ? 3
        : (http_mode == 0 && p->auto_prefer_h1) ? 2 : http_mode;
    if (effective_http_mode == 3 && p->http_limit)
        effective_http_mode = 1;
    bool isolated = effective_http_mode >= 2 || p->split_h2;
    CURLM *selected = ctx->multi;
    int64_t id = 1;
    if (isolated) {
        bool compatible = ctx->trial && ctx->trial_http_mode == effective_http_mode;
        if (!compatible && ctx->trial) {
            retire_trial_pool(ctx);
            if (ctx->trial) {
                p->last_reason = 16;
                return false;
            }
        }
        if (!ctx->trial) {
            ctx->trial = new_pool();
            if (!ctx->trial) {
                p->last_reason = 9;
                return false;
            }
            ctx->trial_id = ++ctx->next_pool_id;
            ctx->trial_http_mode = effective_http_mode;
            curl_multi_setopt(ctx->trial, CURLMOPT_PIPELINING,
                              effective_http_mode == 2 || p->split_h2 ? CURLPIPE_NOTHING : CURLPIPE_MULTIPLEX);
            curl_multi_setopt(ctx->trial, CURLMOPT_MAXCONNECTS, 64L);
            curl_multi_setopt(ctx->trial, CURLMOPT_MAX_HOST_CONNECTIONS, MAX_HOST_CONNECTIONS);
        }
        selected = ctx->trial;
        id = ctx->trial_id;
    }
    if (p->pool != selected) {
        if (p->pool && p->pool == ctx->trial)
            ctx->trial_users--;
        if (selected == ctx->trial)
            ctx->trial_users++;
        p->pool = selected;
        p->pool_id = id;
    }
    p->http_mode = http_mode;
    return true;
}

static struct preconnect *find_preconnect(struct curl_ctx *ctx, const char *origin)
{
    struct preconnect *pre = ctx->preconnects;
    while (pre && (pre->check || strcmp(pre->origin, origin)))
        pre = pre->next;
    return pre;
}

// A stream that rides a preconnected connection did not pay for its setup,
// but everything downstream reads a first request as one that did: its time
// to first byte decides whether the origin is slow, and its rate is a
// capacity sample. So the request is timed from where its connection's
// setup began, less any time the finished connection sat idle. One stream
// inherits a preconnect.
static void inherit_preconnect(struct curl_handle_ref *ref)
{
    struct priv *p = ref->p;
    struct curl_ctx *ctx = p->ctx;
    if (p->preconnect_inherited)
        return;
    int64_t begun, ready = INT64_MAX;
    struct preconnect *pre = find_preconnect(ctx, p->origin);
    if (pre && !pre->inherited) {
        pre->inherited = true;
        begun = pre->started_ns;
    } else if (!pre && !strcmp(p->origin, ctx->preconnect_origin)) {
        begun = ctx->preconnect_started_ns;
        ready = ctx->preconnect_ready_ns;
        if (p->connect_rtt_ms <= 0)
            p->connect_rtt_ms = ctx->preconnect_rtt_ms;
        ctx->preconnect_origin[0] = '\0';
    } else {
        return;
    }
    p->preconnect_inherited = true;
    int64_t until = MPMIN(ready, ref->started_ns);
    if (until > begun)
        ref->started_ns -= until - begun;
}

static size_t initial_range_size(const struct priv *p, int requests)
{
    return MPMIN(p->opts->max_request_size, MPMAX(64 << 10, p->buffer_size / requests));
}

static void select_measured_stream(struct priv *p)
{
    struct curl_ctx *ctx = p->ctx;
    ctx->stream_id = p->stream_id;
    atomic_store(&ctx->restart_guard_ms, 0);
    ctx->selected_requests = p->selected_requests;
    // Seed only the summary; learned concurrency points require real data.
    ctx->capacity = 0;
    ctx->capacity_samples = 0;
    ctx->ttfb_ms = p->ttfb_ms;
    memset(ctx->concurrency, 0, sizeof(ctx->concurrency));
    memset(ctx->lane_capacity, 0, sizeof(ctx->lane_capacity));
    memset(ctx->lane_samples, 0, sizeof(ctx->lane_samples));
}

// Speed is measured on the newest stream that plays the film. Beside it only
// what it opened itself can take over, e.g. the segments after a playlist.
// Without such a stream, as with separate sound and video, it is the one that
// has brought far more.
static void choose_measured_stream(struct curl_ctx *ctx)
{
    struct priv *film = NULL, *current = NULL, *best = NULL;
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        if (p->main_playback && (!film || p->stream_id > film->stream_id))
            film = p;
    }
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        // The film before this one may still be closing.
        if (p != film && ((film && !p->nested) || (ctx->epoch && p->epoch != ctx->epoch)))
            continue;
        if (p->stream_id == ctx->stream_id)
            current = p;
        if (!best || p->total_ordered > best->total_ordered)
            best = p;
    }
    if (!best || best == current ||
        (current && best->total_ordered / 2 <= current->total_ordered))
        return;
    select_measured_stream(best);
}

static void set_playback_paused(struct curl_ctx *ctx, bool paused);

// What the player reported about the film before says nothing about this one,
// and decisions at its start are made only once.
static void forget_playback(struct curl_ctx *ctx)
{
    mp_mutex_lock(&ctx->state_lock);
    ctx->state_pending = false;
    mp_mutex_unlock(&ctx->state_lock);
    set_playback_paused(ctx, false);
    ctx->playback_state = (struct mp_curl_playback_state){0};
    ctx->playback_seeking = false;
    ctx->buffer_seconds = 0;
    ctx->state_updates = 0;
    ctx->demand_started_ns = ctx->demand_window_ns = 0;
    ctx->demand_ewma = ctx->recent_demand = 0;
    ctx->observed_bitrate = ctx->video_bitrate = 0;
    ctx->file_bitrate = 0;
    ctx->media_bitrate = ctx->declared_bitrate;
}

static void add_stream(void *arg)
{
    struct priv *p = arg;
    struct curl_ctx *ctx = p->ctx;
    if (atomic_load_explicit(&ctx->failed, memory_order_relaxed) || !init_primary(p)) {
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }
#if HAVE_STARFISH
    if (!ctx->streams) {
        MP_VERBOSE(p, "TCP receive autotuning limit %s, initial payload window %" PRIu64 " bytes\n",
                   ctx->host_autotune_max > 0 ? "read" : "assumed",
                   mp_curl_linux_initial_window(ctx->host_autotune_max, 0, MP_CURL_WEBOS));
    }
#endif
    if (!ctx->budget.baseline)
        ctx->budget.baseline = p->opts->buffer_size;
    p->buffer_size = MPMAX(2 * CURL_MAX_WRITE_SIZE,
        MPMIN(256 << 10, p->opts->buffer_size / 4));
    if (!mp_curl_budget_reserve_raw(&ctx->budget, p->buffer_size)) {
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }
    p->ring_allocation = p->buffer_size;
    p->buffer = ta_alloc_size(NULL, p->buffer_size);
    if (!p->buffer) {
        mp_curl_budget_release_raw(&ctx->budget, p->ring_allocation);
        p->ring_allocation = 0;
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }
    if (!ctx->epoch && !ctx->streams)
        ctx->declared_bitrate = 0;
    if ((p->main_playback && !p->nested) || (!ctx->epoch && !ctx->streams))
        forget_playback(ctx);
    p->epoch = ctx->epoch ? ctx->epoch : ++ctx->raw_epoch;
    p->stream_id = ++ctx->next_stream_id;
    ctx->spare_seconds = p->opts->spare_seconds;
    p->metric_next = ctx->streams;
    ctx->streams = p;
    p->metric_linked = true;
    if (ctx->epoch) {
        const struct mp_curl_control *policy = &ctx->configured;
        p->opts->parallel_requests = policy->max_requests;
        p->opts->fixed_requests = policy->fixed_requests;
        p->opts->explore = policy->explore;
        p->opts->http_mode = policy->http_mode;
        p->epoch = ctx->epoch;
    }
    int active = atomic_fetch_add_explicit(&ctx->active_streams, 1, memory_order_relaxed) + 1;
    ctx->peak_active_streams = MPMAX(ctx->peak_active_streams, active);
    p->lane_limit = ctx->requests_per_stream = p->opts->parallel_requests;
    ctx->range_bytes = p->opts->max_request_size;
    ctx->ring_bytes = p->opts->buffer_size;
    p->startup = p->opts->max_request_size > 0;
    p->selected_requests = 1;
    if (p->opts->fixed_requests)
        p->selected_requests = MPMIN(p->opts->fixed_requests, p->lane_limit);
    // Minimum shape for matching evidence before startup chooses a count.
    p->segment_size = initial_range_size(p, p->lane_limit);
    p->http_mode = p->opts->http_mode;
    p->pool = ctx->multi;
    p->pool_id = 1;
    select_stream_pool(p);
    p->startup_ns = mp_time_ns();
    curl_multi_setopt(ctx->multi, CURLMOPT_MAXCONNECTS, 64L);
    // While a preconnect to this origin is in flight, the first request
    // may not open a connection beside it: libcurl holds the request
    // until it can multiplex onto that connection or take it over idle,
    // or until the preconnect has kept it waiting too long.
    struct preconnect *pre = find_preconnect(ctx, p->origin);
    if (pre)
        pre->awaited = true;
    curl_multi_setopt(ctx->multi, CURLMOPT_MAX_HOST_CONNECTIONS,
                      pre ? 1L : MAX_HOST_CONNECTIONS);
    choose_measured_stream(ctx);
    MP_TRACE(p, "starting curl request at %" PRIu64 "\n", p->request_start);
    start_request(p);
    warm_opening(p);
}

static void stop_stream(struct priv *p, bool keep_warm)
{
    p->keep_warm = keep_warm;
    stop_dynamic(p);
    p->keep_warm = false;
    if (p->primary_ref.pool)
        cut_transfer(&p->primary_ref);
}

static void fail_tail(struct priv *p)
{
    struct tail_request *tail = p->beside;
    if (!tail)
        return;
    if (tail->ref.pool)
        cut_transfer(&tail->ref);
    tail->waiting = false;
    mp_mutex_lock(&p->mtx);
    tail->failed = tail->received < tail->size;
    mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);
}

static bool tail_running(const struct priv *p)
{
    return p->beside && (p->beside->waiting || p->beside->ref.pool);
}

// Take the place of the next request that ends, and with it a connection
// that is ready.
static void transfer_tail(struct priv *p)
{
    struct tail_request *tail = p->beside;
    int running = 0;
    for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next)
        running += ref->p == p;
    // At the opening the whole batch may just have gone out.
    if (running >= MPMIN(p->selected_requests + !p->served_ranges, p->lane_limit))
        return;
    tail->waiting = false;
    tail->ref.started_ns = tail->ref.last_progress_ns = mp_time_ns();
    if (start_transfer(&tail->ref) != CURLM_OK)
        fail_tail(p);
}

static void drop_tail(struct priv *p)
{
    struct tail_request *tail = p->beside;
    if (!tail)
        return;
    fail_tail(p);
    curl_easy_cleanup(tail->ref.handle);
    mp_curl_budget_release_raw(&p->ctx->budget, tail->size);
    talloc_free(tail);
    p->beside = NULL;
}

static void remove_stream(void *arg)
{
    struct priv *p = arg;
    struct curl_ctx *ctx = p->ctx;
    clear_warm_requests(p, 0);
    drop_tail(p);
    if (p->pool && p->pool == ctx->trial) {
        ctx->trial_users--;
        p->pool = NULL;
    }
    mp_mutex_lock(&ctx->state_lock);
    release_consumer_cpu(p);
    mp_mutex_unlock(&ctx->state_lock);
    stop_stream(p, false);
    if (p->ring_allocation) {
        mp_curl_budget_release_raw(&ctx->budget, p->ring_allocation);
        p->ring_allocation = 0;
        talloc_free(p->buffer);
        p->buffer = NULL;
    }
    if (p->metric_linked) {
        struct priv **link = &ctx->streams;
        while (*link != p)
            link = &(*link)->metric_next;
        *link = p->metric_next;
        atomic_fetch_sub_explicit(&ctx->active_streams, 1, memory_order_relaxed);
        p->metric_linked = false;
        // Record the last socket state before the periodic samples stop.
        if (!ctx->streams)
            ctx->next_link_sample_ns = 0;
        choose_measured_stream(ctx);
        mp_mutex_lock(&p->mtx);
        ctx->delivered_bytes += p->delivered_bytes;
        ctx->coalesced_wakeups += p->coalesced_wakeups;
        ctx->hol_events += p->hol_events;
        ctx->retired_consumer_wait_ns += p->consumer_wait_ns;
        ctx->retired_hol_ns += p->hol_ns;
        ctx->retired_gap_ns += p->gap_ns;
        mp_mutex_unlock(&p->mtx);
    }
    curl_easy_cleanup(p->curl);
    p->curl = NULL;
}

static void plan_restart(struct priv *p)
{
    const struct mp_curl_playback_state *state = &p->ctx->playback_state;
    double rate = p->ctx->media_bitrate / (8 * (state->speed > 0 ? state->speed : 1));
    uint64_t room = p->ctx->budget.baseline + p->ctx->budget.desired_extra;
    // At the opening nobody knows the pictures yet. A distant film cannot
    // ask for the rest of its first ones without another round trip.
    double fps = state->video_fps > 0 || !p->range_grant ? state->video_fps : 24;
    if (p->resuming && p->range_grant) {
        // No picture comes from here. The head of the file is enough.
        if (!p->scrub_end)
            p->restart_end = p->scrub_end = p->request_start + (512 << 10);
        return;
    }
    uint64_t need = mp_curl_restart_bytes(rate, state->cache_wait_seconds,
                                          fps, p->decoder_bytes, room);
    p->restart_end = need ? p->request_start + need : 0;
}

// A distant server has to start a whole batch at once after a jump. Its
// file and its ranges are known, so no reply can tell us more first.
static bool can_seek_ahead(struct priv *p)
{
    return p->main_playback && p->probed && p->dynamic_supported &&
        (p->served_ranges || p->resuming) && // opening asks for all on the first reply
        film_version(p) == 11 && shortest_rtt_ms(p) >= 100 && !p->long_request &&
        !p->pool_transition && !p->refreshing;
}

static void seek_stream(void *arg)
{
    struct seek_request *seek = arg;
    struct priv *p = seek->p;
    drop_tail(p);
    // Changing the requested byte cancels backoff, not an ongoing
    // outage. The first successful read at the new offset ends it.
    int64_t deadline = mp_curl_seek_deadline(learning_time(p->ctx, p->ctx->pass_ns),
                                             p->retry.deadline_ns, p->retry.pending);
    bool ahead = can_seek_ahead(p) && !deadline && p->lane_limit == p->opts->parallel_requests;
    forget_outage(p, mp_time_ns());
    p->cancelled_peer = (p->requests_before_refusal || p->lane_limit == 1) && p->learning_active;
    if (p->lane_limit == 1)
        clear_warm_requests(p, 0);
    // Never carry the temporary count of an unfinished trial into a seek.
    int serving = p->controller.experiment ? p->controller.baseline : p->selected_requests;
    p->restart_generation = p->ctx->sockets_opened;
    if (p->main_playback)
        atomic_store(&p->ctx->restart_guard_ms, 0);
    stop_stream(p, p->lane_limit > 1);
    mp_mutex_lock(&p->mtx);
    p->leaving = false;
    p->seek_reader_start = p->delivered_bytes;
    p->head = p->tail = p->count = 0;
    p->paused = false;
    p->stream_eof = false;
    p->stream_error = 0;
    mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);
    p->request_start = seek->pos;
    p->primary_retry_h2 = false;
    // A seek cancels the previous read. If it already received a new
    // target, that single-use URL may have been spent by the cancelled GET.
    if (p->redirects)
        p->refreshing = false;
    p->retry_count = 0;
    p->rejoined = 0;
    p->unanswered = false;
    p->reconnected = NULL;
    p->retry = (struct server_retry) {
        .deadline_ns = deadline, .pending = !!deadline, .primary = !!deadline,
    };
    reset_phase(p, mp_time_ns());
    // Keep rejection and capacity evidence across seek.
    p->startup = !p->long_request && p->opts->max_request_size > 0;
    p->startup_ns = mp_time_ns();
    p->spares_opened = 0;
    p->seek_probe = true;
    p->seek_pending = p->ctx->state_updates != 0;
    p->played = p->cache_full = false;
    p->refill_rate = 0;
    p->refill_ns = 0;
    p->spread_next_ns = p->spread_start_ns = 0;
    p->spread_sent = 0;
    p->restart_end = 0;
    p->restart_rescued = false;
    p->scrub_end = 0;
    p->resuming = false;
    if (p->seek_pending && p->main_playback) {
        plan_restart(p);
        // A second jump before the reserve fills is usually one of
        // several. Preserve the learned count for when the viewer stops.
        // The first jump also reads an index at the end of the film.
        if (seek->jump != p->last_jump) {
            p->scrubbing = p->last_jump_ns && p->startup_ns - p->last_jump_ns < MP_TIME_S_TO_NS(2) &&
                p->building_reserve && !p->opts->fixed_requests;
            p->last_jump = seek->jump;
            p->last_jump_ns = p->startup_ns;
        }
        if (p->scrubbing)
            p->scrub_end = p->restart_end;
    }
    int best = mp_curl_controller_best(&p->controller, p->lane_limit);
    p->selected_requests = p->long_request ? 1
        : p->opts->fixed_requests ? MPMIN(p->opts->fixed_requests, p->lane_limit)
        : MPMIN(p->lane_limit, MPMAX(best, serving));
    p->urgency = 1;
    p->generation++;
    int64_t now = mp_time_ns();
    p->jumped_ns = ahead && p->heavy_path ? now : 0;
    p->hold_front = ahead && p->heavy_path && warm_requests(p);
    if (p->hold_front && p->content_size - p->request_start > 1 << 20 && !connection_idle(p, now)) {
        // Every open connection still has an old reply to finish.
        p->primary_end = p->request_start + (256 << 10);
        p->primary_done = p->response_ok = false;
        p->primary_response_ns = 0;
        p->request_received = 0;
        p->paused_bytes = 0;
        p->held_primary_ns = now;
    } else {
        start_request(p);
    }
    if (ahead && (p->primary_ref.pool || p->held_primary_ns)) {
        // Until the reply names its version, keep the one in use. What the
        // player reported about its buffer belongs to the old place.
        p->primary_ref.http_version = 11;
        p->ctx->buffer_seconds = 0;
        start_dynamic(p);
    }
}

// Only the reader queues this notification. A synchronous seek or close
// from that same reader is a FIFO barrier for every outstanding notification.
static void service_stream(void *arg)
{
    struct priv *p = arg;
    mp_mutex_lock(&p->mtx);
    p->service_pending = false;
    bool resume = p->paused;
    if (resume) {
        learning_tick(p, mp_time_ns());
        p->paused = false;
        if (p->primary_ref.doubt_ns)
            p->primary_ref.doubt_ns = mp_time_ns();
    }
    mp_mutex_unlock(&p->mtx);
    if (resume) {
        end_ring_wait(p);
        curl_easy_pause(p->curl, CURLPAUSE_CONT);
    }
    if (p->dynamic_started)
        fill_dynamic(p);
}

static void exit_worker(void *arg)
{
    struct curl_ctx *ctx = arg;
    ctx->exit = true;
    mp_dispatch_interrupt(ctx->dispatch); // also break the failed worker's infinite wait
}

static void set_failed(struct curl_ctx *ctx, const char *error)
{
    ctx->error = error;
    atomic_store_explicit(&ctx->failed, true, memory_order_release);
    for (struct priv *p = ctx->streams; p; p = p->metric_next)
        request_failed(p, MPV_ERROR_LOADING_FAILED);
}

static bool curl_failed(struct curl_ctx *ctx, struct mp_log *log, int level)
{
    if (!atomic_load_explicit(&ctx->failed, memory_order_acquire))
        return false;
    mp_msg(log, level, "libcurl failed (%s), falling back to lavf\n", ctx->error);
    return true;
}

static void curl_wakeup(void *arg)
{
    curl_multi_wakeup(arg);
}

// DNS answers and TLS sessions shared by every core in the process, so a
// new playback core resumes TLS instead of repeating full handshakes and
// certificate-chain verification. Cookies and connections are not shared.
static mp_static_mutex share_lock = MP_STATIC_MUTEX_INITIALIZER;
static mp_mutex share_data_locks[CURL_LOCK_DATA_LAST];
static CURLSH *share;
static int share_users;

static void share_lock_cb(CURL *handle, curl_lock_data data,
                          curl_lock_access access, void *userptr)
{
    mp_mutex_lock(&share_data_locks[data]);
}

static void share_unlock_cb(CURL *handle, curl_lock_data data, void *userptr)
{
    mp_mutex_unlock(&share_data_locks[data]);
}

static CURLSH *acquire_share(void)
{
    mp_mutex_lock(&share_lock);
    if (!share) {
        // A share kept after a failed cleanup still owns initialized locks.
        for (int n = 0; n < CURL_LOCK_DATA_LAST; n++)
            mp_mutex_init(&share_data_locks[n]);
        share = curl_share_init();
        if (share &&
            (curl_share_setopt(share, CURLSHOPT_LOCKFUNC, share_lock_cb) ||
             curl_share_setopt(share, CURLSHOPT_UNLOCKFUNC, share_unlock_cb) ||
             curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS) ||
             curl_share_setopt(share, CURLSHOPT_SHARE,
                               CURL_LOCK_DATA_SSL_SESSION)))
        {
            curl_share_cleanup(share);
            share = NULL;
        }
        if (!share) {
            for (int n = 0; n < CURL_LOCK_DATA_LAST; n++)
                mp_mutex_destroy(&share_data_locks[n]);
        }
    }
    if (share)
        share_users++;
    CURLSH *result = share;
    mp_mutex_unlock(&share_lock);
    return result;
}

// Called after the releasing core's handles are gone.
static void release_share(void)
{
    mp_mutex_lock(&share_lock);
    if (share && !--share_users &&
        curl_share_cleanup(share) == CURLSHE_OK)
    {
        share = NULL;
        for (int n = 0; n < CURL_LOCK_DATA_LAST; n++)
            mp_mutex_destroy(&share_data_locks[n]);
    }
    mp_mutex_unlock(&share_lock);
}

// Socket and host probes. They report what the kernel says; every probe
// that cannot answer is unavailable (-1), never a plausible zero.

static int detect_hw_aes(void)
{
#if defined(__APPLE__) && defined(__aarch64__)
    return 1;
#elif defined(__linux__) && defined(__aarch64__) && defined(HWCAP_AES)
    return !!(getauxval(AT_HWCAP) & HWCAP_AES);
#elif defined(__linux__) && defined(__arm__) && defined(HWCAP2_AES)
    return !!(getauxval(AT_HWCAP2) & HWCAP2_AES);
#elif defined(_WIN32) && (defined(__x86_64__) || defined(__i386__))
    // Clang for the MSVC ABI has no runtime for __builtin_cpu_supports().
    int registers[4] = {0};
    __cpuid(registers, 1);
    return !!(registers[2] & (1 << 25));
#elif (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
    __builtin_cpu_init();
    return !!__builtin_cpu_supports("aes");
#else
    return -1;
#endif
}

#if defined(__linux__)
// The field'th whitespace-separated integer of a small /proc file.
static int64_t read_proc_value(const char *path, int field, int64_t unknown)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return unknown;
    long long value = unknown;
    for (int n = 0; n <= field; n++) {
        if (fscanf(f, "%lld", &value) != 1) {
            value = unknown;
            break;
        }
    }
    fclose(f);
    return value;
}
#endif

#if defined(__APPLE__)
static int64_t read_sysctl_value(const char *name)
{
    uint64_t value = 0; // a 4-byte answer fills the low half
    size_t len = sizeof(value);
    if (sysctlbyname(name, &value, &len, NULL, 0) != 0 ||
        (len != 4 && len != 8))
    {
        return -1;
    }
    return len == 4 ? (int64_t)(uint32_t)value : (int64_t)value;
}
#endif

static void probe_host_limits(struct curl_ctx *ctx)
{
    ctx->host_rmem_max = ctx->host_autotune_max = -1;
#if defined(__linux__)
    ctx->host_rmem_max = read_proc_value("/proc/sys/net/core/rmem_max", 0, -1);
    ctx->host_autotune_max = read_proc_value("/proc/sys/net/ipv4/tcp_rmem", 2, -1);
    ctx->adv_win_scale = read_proc_value("/proc/sys/net/ipv4/tcp_adv_win_scale", 0, INT64_MIN);
#elif defined(__APPLE__)
    ctx->host_rmem_max = read_sysctl_value("kern.ipc.maxsockbuf");
    ctx->host_autotune_max = read_sysctl_value("net.inet.tcp.autorcvbufmax");
#endif
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++)
        ctx->sockets[n].fd = CURL_SOCKET_BAD;
}

static bool deny_home(CURL *c, int family, const void *addr)
{
    if (!mp_curl_home_address(family == AF_INET6, addr))
        return false;
    long proxy = 0;
    curl_easy_getinfo(c, CURLINFO_USED_PROXY, &proxy);
    if (proxy)
        return false;
    struct curl_handle_ref *ref = NULL;
    curl_easy_getinfo(c, CURLINFO_PRIVATE, &ref);
    ref->home_denied = true;
    return true;
}

static bool deny_home_socket(CURL *c, const struct curl_sockaddr *address)
{
    const struct sockaddr *sa = &address->addr;
    return (sa->sa_family == AF_INET &&
            deny_home(c, AF_INET, &((const struct sockaddr_in *)sa)->sin_addr)) ||
           (sa->sa_family == AF_INET6 &&
            deny_home(c, AF_INET6, &((const struct sockaddr_in6 *)sa)->sin6_addr));
}

// Reusing a connection skips the socket callback. Check the peer before
// sending a request, even when another file opened the connection.
static int check_peer(void *data, char *ip, char *local, int port, int local_port)
{
    unsigned char addr[16];
    int family = strchr(ip, ':') ? AF_INET6 : AF_INET;
    // Another address may have won the race after a refused candidate.
    struct curl_handle_ref *ref = NULL;
    curl_easy_getinfo(data, CURLINFO_PRIVATE, &ref);
    ref->home_denied = false;
    if (inet_pton(family, ip, addr) != 1 || deny_home(data, family, addr))
        return CURL_PREREQFUNC_ABORT;
    return CURL_PREREQFUNC_OK;
}

// Lets one trace read a socket until its owner closes it.
struct socket_watch {
    curl_socket_t fd; // CURL_SOCKET_BAD once closed; under watch_lock
    struct socket_watch *next;
};

#if HAVE_SOCKET_PROBES
static void record_link(struct curl_ctx *ctx, struct curl_socket_info *info,
                        int64_t now, enum mp_curl_idle reason)
{
    if (info->tcp) {
        mp_curl_read_tcp(info->fd, &info->state);
        int64_t window = info->state.link.window;
#if defined(__linux__)
        if (window < 0) {
            window = mp_curl_linux_window(window, info->state.link.rcvbuf, ctx->adv_win_scale,
                                          info->state.link.window_cap, info->body_bytes);
        }
#endif
        info->max_window = MPMAX(info->max_window, window);
        info->window_exercised = mp_curl_window_exercised(info->max_window, info->body_bytes);
        if (info->state.link.out_of_order > info->out_of_order && ctx->streams)
            mp_curl_flight_lost(&info->flight, now, round_trip(ctx->streams, info));
        info->out_of_order = MPMAX(info->out_of_order, info->state.link.out_of_order);
    } else {
        info->state.link.rcvbuf = info->receive_buffer;
    }
    struct priv *p = ctx->streams;
    if (info->tcp && ctx->epoch && p && p->building_reserve &&
        !elsewhere(p, info) && reason != MP_CURL_CLOSED && !ctx->background_network)
    {
        int last = (info->next_reading + MP_CURL_LINK_READINGS - 1) % MP_CURL_LINK_READINGS;
        int64_t before = info->num_readings ? info->readings[last].out_of_order : 0;
        int guard = mp_curl_restart_guard_ms(info->state.link.base_delay_us, before,
                                             info->state.link.out_of_order);
        if (guard)
            atomic_store(&ctx->restart_guard_ms, guard);
    }
    struct mp_curl_link_reading *reading = &info->readings[info->next_reading];
    *reading = info->state.link;
    reading->t_us = now / 1000;
    // What arrived in order less what is still unread is what we have read.
    reading->bytes = info->state.received >= 0 && reading->unread >= 0
        ? info->state.received - reading->unread : info->body_bytes;
    reading->idle_reason = reason;
    info->next_reading = (info->next_reading + 1) % MP_CURL_LINK_READINGS;
    info->num_readings = MPMIN(info->num_readings + 1, MP_CURL_LINK_READINGS);
}

// Ten readings a second while something is on its way, so that a queue or a
// pause shows; twice a second while everything waits for the reader. A worker
// with data to receive is awake far more often than either. Requests may follow
// one another every 100 ms too, so an even pace would always catch them at the
// same point, all waiting or all receiving.
static void sample_links(struct curl_ctx *ctx, int64_t now)
{
    bool receiving = false;
    for (struct curl_handle_ref *ref = ctx->handles; ref; ref = ref->next) {
        receiving |= ref->kind != CURL_HANDLE_WARM && !(ref->kind == CURL_HANDLE_PRIMARY && ref->p->paused);
        if (!ref->first_byte_ns)
            identify_connection(ref);
    }
    ctx->next_link_sample_ns = now + MP_TIME_MS_TO_NS(receiving
        ? mp_rand_in_range32(&ctx->link_sample_rand, 70, 131) : 500);
    // At rest, wake up once for both kinds of sample.
    if (!receiving && ctx->next_socket_sample_ns > now)
        ctx->next_link_sample_ns = ctx->next_socket_sample_ns;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *info = &ctx->sockets[n];
        if (info->fd == CURL_SOCKET_BAD)
            continue;
        // One that has not been matched to a request yet is still connecting.
        record_link(ctx, info, now, info->connection_id
            ? idle_reason(ctx, info->connection_id, now) : MP_CURL_AWAITING_HEADERS);
    }
}

static int close_socket_cb(void *clientp, curl_socket_t fd)
{
    struct curl_ctx *ctx = clientp;
    ctx->open_socket_count--;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *info = &ctx->sockets[n];
        if (info->fd == fd) {
            mp_curl_budget_release_socket(&ctx->budget, info->charge);
            info->closed_ns = mp_time_ns();
            record_link(ctx, info, info->closed_ns, MP_CURL_CLOSED);
            info->fd = CURL_SOCKET_BAD;
            break;
        }
    }
    mp_mutex_lock(&ctx->watch_lock);
    for (struct socket_watch *watch = ctx->watches; watch; watch = watch->next) {
        if (watch->fd == fd)
            watch->fd = CURL_SOCKET_BAD;
    }
    mp_mutex_unlock(&ctx->watch_lock);
#if defined(_WIN32)
    return closesocket(fd);
#else
    return close(fd);
#endif
}

static int receive_buffer(curl_socket_t fd)
{
    int value;
#if defined(_WIN32)
    int len = sizeof(value);
#else
    socklen_t len = sizeof(value);
#endif
    return getsockopt(fd, SOL_SOCKET, SO_RCVBUF, (void *)&value, &len) ? -1 : value;
}

static bool ask_receive_buffer(void *opaque, int bytes)
{
    return !setsockopt(*(curl_socket_t *)opaque, SOL_SOCKET, SO_RCVBUF, (void *)&bytes, sizeof(bytes));
}

// Leave TCP autotuning enabled. Only QUIC needs a socket reservation.
static curl_socket_t open_socket(struct curl_ctx *ctx, struct priv *p,
                                 struct curl_sockaddr *address)
{
    int type = address->socktype;
    int kind = type;
#ifdef SOCK_CLOEXEC
    kind &= ~SOCK_CLOEXEC;
    type |= SOCK_CLOEXEC;
#endif
#ifdef SOCK_NONBLOCK
    kind &= ~SOCK_NONBLOCK;
#endif
    curl_socket_t fd = socket(address->family, type, address->protocol);
    if (fd == CURL_SOCKET_BAD)
        return fd;
#if !defined(SOCK_CLOEXEC) && !defined(_WIN32)
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif

    ctx->open_socket_count++;
    ctx->sockets_opened++;
    struct curl_socket_info *info = NULL;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *slot = &ctx->sockets[n];
        if (slot->fd == CURL_SOCKET_BAD && (!info || slot->closed_ns < info->closed_ns))
            info = slot;
    }
    bool udp = kind == SOCK_DGRAM;
    int requested = 0;
    if (p && udp) {
        requested = mp_curl_udp_receive_bytes(ctx->media_bitrate, ctx->lateness_p99_ms);
        p->udp_requested = requested;
    }

    int status = 0, accepted = 0;
    uint64_t charge = 0;
    double least = ctx->media_bitrate / 8 * 1.75 * .025;
    if (requested) {
        status = 3;
        if (info && mp_curl_budget_reserve_socket(&ctx->budget, MP_CURL_RMEM_FACTOR * requested)) {
            charge = MP_CURL_RMEM_FACTOR * requested;
            accepted = mp_curl_accepted_buffer(requested, MPMAX(64 << 10, ceil(least)),
                                               ask_receive_buffer, &fd);
            if (accepted) {
                status = 1;
                mp_curl_budget_release_socket(&ctx->budget, charge - MP_CURL_RMEM_FACTOR * accepted);
                charge = MP_CURL_RMEM_FACTOR * accepted;
            }
        }
    }

    int effective = receive_buffer(fd);
    int usable = effective;
#if defined(__linux__)
    // Linux reports twice the clamped request, including protocol overhead.
    usable = effective < 0 ? -1 : effective / 2;
#endif
    if (status == 1 && usable < requested)
        status = 2;
    // Android hides the limit. It shows where the system granted less than
    // it accepted. A refusal can have passed by the next film.
    if (status == 2 && usable < accepted && ctx->host_rmem_max < 0)
        ctx->host_rmem_max = usable;
    if (p && udp) {
        p->udp_effective = effective;
        if (status == 3 || usable < least) {
            mp_curl_budget_release_socket(&ctx->budget, charge);
            p->last_reason = MP_CURL_REASON_H3_BUFFER;
            p->udp_limited = true;
            close_socket_cb(ctx, fd);
            return CURL_SOCKET_BAD;
        }
    }
    if (!info) {
        ctx->socket_snapshot_truncated = true;
        return fd;
    }
    *info = (struct curl_socket_info) {
        .fd = fd, .tcp = kind == SOCK_STREAM, .charge = charge,
        .generation = ctx->sockets_opened, .receive_buffer = effective,
        .receive_requested = requested, .receive_status = status,
        .udp_drops = -1, .readings = info->readings,
    };
    if (!info->readings)
        info->readings = talloc_array(NULL, struct mp_curl_link_reading, MP_CURL_LINK_READINGS);
    if (address->addrlen <= sizeof(info->peer)) {
        memcpy(&info->peer, &address->addr, address->addrlen);
        info->peer_length = address->addrlen;
    }
    mp_curl_clear_tcp_state(&info->state);
#if defined(__linux__) && !defined(__ANDROID__)
    struct stat stat;
    if (udp && fstat(fd, &stat) == 0)
        info->inode = stat.st_ino;
#endif
    return fd;
}
#endif

static curl_socket_t open_socket_cb(void *clientp, curlsocktype purpose,
                                    struct curl_sockaddr *address)
{
    CURL *c = clientp;
    struct curl_handle_ref *ref = NULL;
    curl_easy_getinfo(c, CURLINFO_PRIVATE, &ref);
    struct priv *p = ref->p;
    if (!p->opts->allow_home && deny_home_socket(c, address))
        return CURL_SOCKET_BAD;
#if HAVE_SOCKET_PROBES
    curl_socket_t fd = open_socket(p->ctx, p, address);
    for (int n = 0; n < MP_CURL_MAX_SOCKETS && fd != CURL_SOCKET_BAD; n++) {
        struct curl_socket_info *info = &p->ctx->sockets[n];
        if (info->fd == fd) {
            info->opener = c;
            info->opened_ns = mp_time_ns();
        }
    }
    // At the very start the distance is not known yet.
    if (shortest_rtt_ms(p) <= 100)
        p->connect_due_ns = mp_time_ns() + MP_TIME_MS_TO_NS(1);
    return fd;
#else
    return socket(address->family, address->socktype, address->protocol);
#endif
}

static curl_socket_t open_preconnect_socket_cb(void *clientp, curlsocktype purpose,
                                               struct curl_sockaddr *address)
{
    struct preconnect *pre = clientp;
    if (!pre->allow_home && deny_home_socket(pre->ref.handle, address))
        return CURL_SOCKET_BAD;
#if HAVE_SOCKET_PROBES
    return open_socket(pre->ctx, NULL, address);
#else
    return socket(address->family, address->socktype, address->protocol);
#endif
}

#if HAVE_SOCKET_PROBES
static void sample_udp_drops(struct curl_ctx *ctx)
{
#if defined(__linux__) && !defined(__ANDROID__)
    const char *paths[] = {"/proc/net/udp", "/proc/net/udp6"};
    bool any = false;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *info = &ctx->sockets[n];
        any |= info->fd != CURL_SOCKET_BAD && info->inode != 0;
        info->udp_drops = -1;
    }
    if (!any)
        return;
    for (int path = 0; path < MP_ARRAY_SIZE(paths); path++) {
        FILE *file = fopen(paths[path], "r");
        if (!file)
            continue;
        char line[1024];
        while (fgets(line, sizeof(line), file)) {
            unsigned long long inode, drops;
            if (sscanf(line, "%*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %*s %*s %llu",
                       &inode, &drops) != 2)
                continue;
            for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
                struct curl_socket_info *socket = &ctx->sockets[n];
                if (socket->fd != CURL_SOCKET_BAD && !socket->tcp && socket->inode == inode)
                    socket->udp_drops = drops <= INT64_MAX ? drops : -1;
            }
        }
        fclose(file);
    }
#endif
}

// What one connection learned about its path holds for another only between
// the same two ends. The numbers mean nothing outside this core.
static void number_path(struct curl_ctx *ctx, struct curl_socket_info *info)
{
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *other = &ctx->sockets[n];
        if (other->path && other->family == info->family && other->peer_port == info->peer_port &&
            !memcmp(other->local_address, info->local_address, 16) &&
            !memcmp(other->peer_address, info->peer_address, 16))
        {
            info->path = other->path;
            return;
        }
    }
    info->path = ++ctx->last_path;
}

static void sample_sockets(struct curl_ctx *ctx)
{
    sample_udp_drops(ctx);
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *info = &ctx->sockets[n];
        if (info->fd == CURL_SOCKET_BAD)
            continue;
        info->receive_buffer = receive_buffer(info->fd);
        if (info->endpoints_valid)
            continue;
        struct sockaddr_storage local = { 0 }, peer = { 0 };
#if defined(_WIN32)
        int local_len = sizeof(local), peer_len = sizeof(peer);
#else
        socklen_t local_len = sizeof(local), peer_len = sizeof(peer);
#endif
        info->endpoints_valid = false;
        if (getsockname(info->fd, (struct sockaddr *)&local, &local_len) == 0
            && getpeername(info->fd, (struct sockaddr *)&peer, &peer_len) == 0 && local.ss_family == peer.ss_family) {
            info->family = local.ss_family;
            if (local.ss_family == AF_INET && local_len >= sizeof(struct sockaddr_in)
                && peer_len >= sizeof(struct sockaddr_in)) {
                const struct sockaddr_in *l = (const struct sockaddr_in *)&local;
                const struct sockaddr_in *r = (const struct sockaddr_in *)&peer;
                info->local_port = ntohs(l->sin_port);
                info->peer_port = ntohs(r->sin_port);
                memcpy(info->local_address, &l->sin_addr, 4);
                memcpy(info->peer_address, &r->sin_addr, 4);
                info->endpoints_valid = true;
            } else if (local.ss_family == AF_INET6 && local_len >= sizeof(struct sockaddr_in6)
                && peer_len >= sizeof(struct sockaddr_in6)) {
                const struct sockaddr_in6 *l = (const struct sockaddr_in6 *)&local;
                const struct sockaddr_in6 *r = (const struct sockaddr_in6 *)&peer;
                info->local_port = ntohs(l->sin6_port);
                info->peer_port = ntohs(r->sin6_port);
                memcpy(info->local_address, &l->sin6_addr, 16);
                memcpy(info->peer_address, &r->sin6_addr, 16);
                info->endpoints_valid = true;
            }
        }
        if (info->endpoints_valid)
            number_path(ctx, info);
    }
}
#endif

// CPU clocks and rate scans run at most once per controller tick, never per
// body chunk or metrics request. A shared worker cannot attribute a mixed-
// protocol window, so those windows explicitly have no protocol CPU sample.
static double lateness_percentile(struct curl_ctx *ctx, unsigned percent)
{
    uint64_t rank = (ctx->lateness_samples * percent + 99) / 100;
    uint64_t count = 0;
    int64_t upper_ns = 0;
    for (int n = 0; n < MP_ARRAY_SIZE(ctx->lateness_bins); n++) {
        count += ctx->lateness_bins[n];
        if (count >= rank)
            return MPMAX(upper_ns, n == MP_ARRAY_SIZE(ctx->lateness_bins) - 1 ? ctx->lateness_window_max_ns : 0) / 1e6;
        upper_ns = n == 0 ? 1000 : upper_ns * 2;
    }
    return upper_ns / 1e6;
}

static void measurement_tick(struct curl_ctx *ctx, int64_t now)
{
    if (now < ctx->next_tick_ns)
        return;
    ctx->next_tick_ns = now + RATE_BUCKET_NS;
    if (now >= ctx->next_lateness_window_ns) {
        ctx->lateness_available = ctx->lateness_samples > 0;
        ctx->lateness_p50_ms = ctx->lateness_available ? lateness_percentile(ctx, 50) : 0;
        ctx->lateness_p99_ms = ctx->lateness_available ? lateness_percentile(ctx, 99) : 0;
        memset(ctx->lateness_bins, 0, sizeof(ctx->lateness_bins));
        ctx->lateness_samples = 0;
        ctx->lateness_window_max_ns = 0;
        ctx->next_lateness_window_ns = now + MP_TIME_S_TO_NS(1);
    }
    int64_t cpu = mp_thread_cpu_time_ns(mp_thread_current_id());
    ctx->thread_cpu_ns = cpu;
    if (ctx->cpu_window_ns && now > ctx->cpu_window_ns && ctx->last_cpu_ns >= 0 && cpu >= ctx->last_cpu_ns) {
        ctx->worker_cpu = (double)(cpu - ctx->last_cpu_ns) / (now - ctx->cpu_window_ns);
        ctx->worker_cpu_available = true;
    } else {
        ctx->worker_cpu_available = false;
    }
    ctx->cpu_window_ns = now;
    bool available = ctx->last_cpu_ns >= 0 && cpu >= ctx->last_cpu_ns;
    int protocol = -1;
    for (int n = 0; n < 4; n++) {
        if (ctx->protocol_ordered[n] != ctx->protocol_previous[n])
            protocol = protocol == -1 && n < 3 ? n : -2;
    }
    for (int n = 0; n < 3; n++) {
        uint64_t bytes = ctx->protocol_ordered[n] - ctx->protocol_previous[n];
        ctx->protocol_metrics[n] = (struct mp_curl_protocol_metrics) {
            .http_version = n == 0 ? 11
                : n == 1           ? 20
                                   : 30,
            .ordered_bytes = ctx->protocol_ordered[n],
            .cpu_available = available && protocol == n && bytes > 0,
            .cpu_ns_per_ordered_byte
            = available && protocol == n && bytes > 0 ? (double)(cpu - ctx->last_cpu_ns) / bytes : 0,
        };
    }
    memcpy(ctx->protocol_previous, ctx->protocol_ordered, sizeof(ctx->protocol_previous));
    ctx->last_cpu_ns = cpu;
    rate_current(&ctx->traffic, now);
    for (int n = 0; n < MP_CURL_MAX_LANES; n++)
        rate_current(&ctx->lanes[n], now);
}

// The limit was none, or nobody knows any more. Each film on this server
// then begins anew with what it used before.
static void withdraw_limit(struct curl_ctx *ctx, const char *origin)
{
    mp_mutex_lock(&origin_lock);
    for (int n = 0; n < MP_ARRAY_SIZE(origins); n++) {
        if (!strcmp(origins[n].key, origin))
            origins[n].connections = origins[n].busy = origins[n].close_limit_ns = 0;
    }
    mp_mutex_unlock(&origin_lock);
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        if (p->close_limit_ns && !strcmp(p->origin, origin)) {
            p->close_limit_ns = mp_time_ns();
            p->busy = 0;
            MP_VERBOSE(p, "further connections work again\n");
        }
    }
}

static void finish_preconnect(struct curl_ctx *ctx, struct preconnect *pre, bool connected)
{
    struct preconnect **link = &ctx->preconnects;
    while (*link && *link != pre)
        link = &(*link)->next;
    if (*link)
        *link = pre->next;
    if (pre->check && !pre->refused)
        withdraw_limit(ctx, pre->origin);
    curl_off_t connect = 0, resolved = 0, ready = 0;
    if (connected && !pre->inherited && !pre->check &&
        curl_easy_getinfo(pre->ref.handle, CURLINFO_CONNECT_TIME_T, &connect) == CURLE_OK &&
        curl_easy_getinfo(pre->ref.handle, CURLINFO_NAMELOOKUP_TIME_T, &resolved) == CURLE_OK &&
        curl_easy_getinfo(pre->ref.handle, CURLINFO_PRETRANSFER_TIME_T, &ready) == CURLE_OK &&
        connect > resolved)
    {
        snprintf(ctx->preconnect_origin, sizeof(ctx->preconnect_origin), "%s", pre->origin);
        ctx->preconnect_rtt_ms = (connect - resolved) / 1000.0;
        ctx->preconnect_started_ns = pre->started_ns;
        ctx->preconnect_ready_ns = pre->started_ns + ready * 1000;
    }
    curl_multi_remove_handle(ctx->multi, pre->ref.handle);
    curl_easy_cleanup(pre->ref.handle);
    talloc_free(pre);
    if (!ctx->preconnects)
        curl_multi_setopt(ctx->multi, CURLMOPT_MAX_HOST_CONNECTIONS, MAX_HOST_CONNECTIONS);
}

// When a load stops waiting for a preconnect. While the connection is being
// set up, the load would be setting up the same one. Then an HTTP/1.1
// connection is free only once the request's reply is in, and the load waits
// for that as long again as the setup took: past it, a connection of its own
// would have been the quicker one. The reply also takes the server's time,
// which a quick setup says nothing about, so the wait is at least a tenth of
// a second. A server that never answers the request costs the load that
// wait, where it used to cost the request's five-second limit.
static int64_t preconnect_wait_end(const struct preconnect *pre)
{
    if (!pre->awaited || !pre->ready_ns)
        return INT64_MAX;
    return pre->ready_ns + MPMAX(pre->ready_ns - pre->started_ns, MP_TIME_MS_TO_NS(100));
}

static void retire_connections(struct curl_ctx *ctx)
{
    ctx->retired_ns = mp_time_ns();
    curl_multi_setopt(ctx->multi, CURLMOPT_NETWORK_CHANGED, (long)CURLMNWC_CLEAR_CONNS);
    if (ctx->trial)
        curl_multi_setopt(ctx->trial, CURLMOPT_NETWORK_CHANGED, (long)CURLMNWC_CLEAR_CONNS);
}

// Compare clocks that differ by time spent asleep. Comparing BOOTTIME
// against Linux's RAW clock would also accumulate frequency corrections.
static bool woke_from_sleep(int64_t *offset)
{
    int64_t delta;
#if defined(__linux__) && defined(CLOCK_BOOTTIME)
    struct timespec boot, awake;
    if (clock_gettime(CLOCK_BOOTTIME, &boot) || clock_gettime(CLOCK_MONOTONIC, &awake))
        return false;
    delta = MP_TIME_S_TO_NS((int64_t)boot.tv_sec - awake.tv_sec) + boot.tv_nsec - awake.tv_nsec;
#elif defined(__APPLE__) && defined(CLOCK_MONOTONIC_RAW)
    // Darwin MONOTONIC_RAW includes sleep, mach_absolute_time does not.
    struct timespec boot;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &boot))
        return false;
    delta = MP_TIME_S_TO_NS(boot.tv_sec) + boot.tv_nsec - mp_time_ns();
#else
    // In particular, Windows performance counters already count sleep.
    return false;
#endif
    bool woke = *offset != INT64_MIN && delta - *offset >= MP_TIME_S_TO_NS(2);
    *offset = delta;
    return woke;
}

// A phone freezes an app it has put away while the clocks go on, Windows
// counts its sleep, and a slow disk or a busy machine can hold up this thread.
// All alike, the loop comes back far later than it asked for. Nobody had the
// chance to answer meanwhile, so deadlines begin anew. Idle connections may be
// gone without a word. What is under way goes on, unless it stays silent.
#define FROZEN_NS MP_TIME_S_TO_NS(5)
static void resume_late(struct curl_ctx *ctx, int64_t now)
{
    retire_connections(ctx);
    while (ctx->preconnects)
        finish_preconnect(ctx, ctx->preconnects, false);
    ctx->preconnect_origin[0] = '\0';
    ctx->pause_serial++;
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        clear_warm_requests(p, 0);
        fail_tail(p);
        p->phase_invalid = true;
        p->startup_ns = now;
        if (p->retry.deadline_ns) {
            p->retry.deadline_ns = !p->probed && !p->nested ? now + MP_TIME_S_TO_NS(5)
                : mp_curl_read_deadline(learning_time(ctx, now), 0, true);
        }
    }
    for (struct curl_handle_ref *ref = ctx->handles; ref; ref = ref->next) {
        if (!ref->asked_anew || ref->received)
            ref->doubt_ns = now;
    }
}

// curl checks the age of a connection only when it looks for one to reuse.
// In a long pause close what by then it would not reuse any more.
static int64_t close_idle_connections(struct curl_ctx *ctx, int64_t now)
{
    if (ctx->active_requests || ctx->preconnects || ctx->idle_since_ns == INT64_MAX)
        return INT64_MAX;
#if HAVE_SOCKET_PROBES
    if (!ctx->open_socket_count)
        return INT64_MAX;
#endif
    if (!ctx->idle_since_ns)
        ctx->idle_since_ns = now;
    int64_t end = ctx->idle_since_ns +
        MP_TIME_S_TO_NS(ctx->spare_seconds > 0 ? ctx->spare_seconds : 120);
    if (now < end)
        return end;
    ctx->idle_since_ns = INT64_MAX;
    retire_connections(ctx);
    return INT64_MAX;
}

static void release_overdue_preconnects(struct curl_ctx *ctx, int64_t now)
{
    struct preconnect *pre = ctx->preconnects;
    while (pre) {
        struct preconnect *next = pre->next;
        // Removing the request frees its connection, or closes it, and
        // libcurl lets the held request go.
        if (now >= preconnect_wait_end(pre))
            finish_preconnect(ctx, pre, false);
        pre = next;
    }
}

static MP_THREAD_VOID curl_thread(void *arg)
{
    mp_thread_set_name("curl");
    struct curl_ctx *ctx = arg;
    ctx->next_pool_id = 1;
    ctx->idle_since_ns = INT64_MAX;
    ctx->thread_started_ns = mp_time_ns();
    ctx->thread_cpu_started_ns =
        mp_thread_cpu_time_ns(mp_thread_current_id());
    ctx->thread_cpu_ns = ctx->last_cpu_ns = ctx->thread_cpu_started_ns;
    ctx->next_tick_ns = ctx->thread_started_ns + RATE_BUCKET_NS;
    ctx->next_lateness_window_ns = ctx->thread_started_ns + MP_TIME_S_TO_NS(1);
    probe_host_limits(ctx);
    ctx->link_sample_rand = mp_rand_seed(0);

    if (ctx->multi)
        ctx->share = acquire_share();

    int64_t sleep_offset = INT64_MIN;
    int64_t due = INT64_MAX;
    while (!ctx->exit) {
        // libcurl is unusable, but commands are still sent to this thread, so
        // keep serving them until shutdown, or their senders would wait forever.
        if (atomic_load_explicit(&ctx->failed, memory_order_relaxed)) {
            mp_dispatch_queue_process(ctx->dispatch, INFINITY);
            continue;
        }

        ctx->iterations++;
        int64_t dispatch_start = mp_time_ns();
        // A queued seek or open must not pick a pre-sleep connection.
        if (woke_from_sleep(&sleep_offset))
            resume_network(ctx, dispatch_start);
        // Only here, before anything looks at a deadline. Deadlines go by the
        // start of the pass: what holds it up later shows in the next one.
        ctx->pass_ns = dispatch_start;
        if (dispatch_start - FROZEN_NS >= due)
            resume_late(ctx, dispatch_start);
        mp_dispatch_queue_process(ctx->dispatch, 0);
        apply_playback_state(ctx);
        ctx->dispatch_ns += mp_time_ns() - dispatch_start;
        measurement_tick(ctx, mp_time_ns());
#if HAVE_SOCKET_PROBES
        if (mp_time_ns() >= ctx->next_socket_sample_ns) {
            ctx->next_socket_sample_ns = mp_time_ns() + MP_TIME_MS_TO_NS(500);
            sample_sockets(ctx);
        }
        if (mp_time_ns() >= ctx->next_link_sample_ns)
            sample_links(ctx, mp_time_ns());
#endif

        // Stop early to avoid delays, this happens only when player is closing.
        if (ctx->exit)
            break;

        int running = 0;
        int64_t perform_start = mp_time_ns();
        CURLMcode mres = curl_multi_perform(ctx->multi, &running);
        if (mres == CURLM_OK && ctx->trial)
            mres = curl_multi_perform(ctx->trial, &running);
        ctx->perform_ns += mp_time_ns() - perform_start;
        if (mres != CURLM_OK && mres != CURLM_CALL_MULTI_PERFORM) {
            set_failed(ctx, curl_multi_strerror(mres));
            continue;
        }

        if (ctx->path_changed) {
            ctx->path_changed = false;
            retire_connections(ctx);
        }
        CURLMsg *msg;
        int left = 0;
        dispatch_start = mp_time_ns();
        CURLM *pools[] = {ctx->multi, ctx->trial};
        ctx->in_completions = true;
        for (int pool = 0; pool < MP_ARRAY_SIZE(pools); pool++) {
        while (pools[pool] && (msg = curl_multi_info_read(pools[pool], &left))) {
            if (msg->msg != CURLMSG_DONE)
                continue;
            struct curl_handle_ref *ref = NULL;
            curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &ref);
            if (ref && ref->kind == CURL_HANDLE_PRECONNECT) {
                struct preconnect *pre = (struct preconnect *)ref;
                // A server can let it in and then not serve it. Only silence
                // leads to this check, never a 403. Many answer that for their
                // root to anyone, so here it says nothing about connections.
                long status = 0;
                curl_easy_getinfo(pre->ref.handle, CURLINFO_RESPONSE_CODE, &status);
                pre->refused = !status || status == 429 || status == 503 || status == 509;
                finish_preconnect(ctx, pre, msg->data.result == CURLE_OK);
                continue;
            }
            mp_assert(ref && ref->p);
            refresh_handle(ref);
            if (ref->requested_h3 && ref->http_version > 0 && ref->http_version < 30 &&
                !ref->p->udp_limited) {
                downgrade_http(ref->p, ref, NULL, CURLE_QUIC_CONNECT_ERROR);
                ref->fresh_connection = false; // the TCP winner is reusable
            }
            CURLcode result = msg->data.result;
            // curl's own clocks went on as well.
            if (result == CURLE_OPERATION_TIMEDOUT && ref->doubt_ns && ask_anew(ref)) {
                finish_curl_request(ctx, false);
                continue;
            }
            // A connection close must not turn a short validated HTTP body
            // into successful EOF even if a QUIC backend reports CURLE_OK.
            if (result == CURLE_OK && ref->kind == CURL_HANDLE_PRIMARY &&
                ref->p->seekable && ref->p->reply_ranged && ref->p->response_ok) {
                curl_off_t expected = -1;
                curl_easy_getinfo(ref->handle, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &expected);
                // A range is never empty.
                if (!ref->p->request_received ||
                    (expected >= 0 && ref->p->request_received < expected))
                    result = CURLE_PARTIAL_FILE;
            }
            if (result == CURLE_OK && ref->kind == CURL_HANDLE_DYNAMIC) {
                struct dynamic_request *request = (struct dynamic_request *)ref;
                if (request->response_ok && request->fetch_pos < request->length)
                    result = CURLE_PARTIAL_FILE;
            }
            bool succeeded = result == CURLE_OK;
            if (ref->kind == CURL_HANDLE_WARM) {
                succeeded = false;
            } else if (ref->kind == CURL_HANDLE_PRIMARY) {
                succeeded = succeeded && ref->p->response_ok &&
                            !atomic_load_explicit(&ref->p->aborted,
                                                  memory_order_relaxed);
            } else {
                struct dynamic_request *request = (struct dynamic_request *)ref;
                succeeded = succeeded && request->response_ok && request->range && request->fetch_pos == request->length
                    && !atomic_load_explicit(&request->ref.p->aborted, memory_order_relaxed);
            }
            detach_transfer(ref, succeeded);
            finish_curl_request(ctx, succeeded || (ref->kind == CURL_HANDLE_WARM && result == CURLE_OK));
            if (ref->p->beside && ref == &ref->p->beside->ref) {
                fail_tail(ref->p);
            } else if (ref->kind == CURL_HANDLE_WARM) {
                struct warm_request **link = &ctx->warm;
                while (*link && &(*link)->ref != ref)
                    link = &(*link)->next;
                if (*link) {
                    struct warm_request *warm = *link;
                    *link = warm->next;
                    // Give it a piece. After a distant jump the front waits for it.
                    if (warm->opening || ref->p->heavy_path)
                        ref->p->next_service_ns = 0;
                    if (warm->opening) {
                        long status = 0;
                        curl_easy_getinfo(ref->handle, CURLINFO_RESPONSE_CODE, &status);
                        // Many servers forbid their root page. That
                        // refuses a connection only if others may see it.
                        int *first = &ref->p->opening_status;
                        *first = *first ? *first : status;
                        bool refused = status == 429 || status == 503 || status == 509 ||
                                       (status != *first && (status == 403 || *first == 403));
                        if (result != CURLE_OK || refused) {
                            opening_refused(ref->p, refused);
                            clear_warm_requests(ref->p, 0);
                        }
                    }
                    curl_easy_cleanup(ref->handle);
                    curl_slist_free_all(warm->headers);
                    talloc_free(warm);
                }
            } else if (ref->kind == CURL_HANDLE_PRIMARY) {
                on_done(ref->p, result);
            } else {
                struct dynamic_request *request = (struct dynamic_request *)ref;
                on_dynamic_done(request, result);
            }
        }

        }
        ctx->in_completions = false;
        int64_t service_now = mp_time_ns();
        int64_t next_retry = INT64_MAX;
        release_overdue_preconnects(ctx, service_now);
        for (struct priv *p = ctx->streams; p; p = p->metric_next) {
            if ((p->retry.pending || p->retry.resume_ns) &&
                !ctx->configured.suspend_retries &&
                !p->stream_error && !atomic_load(&p->aborted))
            {
                // Opening is a blocking read too. A speculative range cannot
                // spend the viewer's budget while earlier bytes still play.
                bool opening = !p->probed && !p->nested;
                int64_t clock = opening ? ctx->pass_ns : learning_time(ctx, ctx->pass_ns);
                if (opening && !p->retry.deadline_ns) {
                    p->retry.deadline_ns = clock + MP_TIME_S_TO_NS(5);
                } else if (!p->retry.deadline_ns && !ctx->playback_paused) {
                    mp_mutex_lock(&p->mtx);
                    if (!p->probed || (p->consumer_waiting && !stream_readable(p)))
                        p->retry.deadline_ns = mp_curl_read_deadline(
                            clock, ctx->playback_state.retry_buffer_seconds,
                            ctx->playback_state.paused_for_cache);
                    mp_mutex_unlock(&p->mtx);
                }
                if (p->retry.deadline_ns && clock >= p->retry.deadline_ns) {
                    MP_ERR(p, "Network retry deadline exceeded\n");
                    request_failed(p, MPV_ERROR_NETWORK);
                } else {
                    // A batch of refused connections can leave one socket
                    // delivering normally. Reuse it as soon as it is free.
                    // A retry of the same hole always waits. Retry-After is
                    // the answer to the connection that was one too many, so
                    // the others only let the burst of refusals end.
                    bool burst = service_now - p->retry.refusal_ns < MP_TIME_MS_TO_NS(250);
                    bool survivor = p->retry.peer_served &&
                                    (p->lane_limit == 1 || (p->retry.after && !burst)) &&
                                    p->retry.pending && !p->retry.must_wait;
                    if (p->retry.resume_ns && (service_now >= p->retry.resume_ns || survivor)) {
                        p->retry.resume_ns = 0;
                        p->retry.must_wait = p->retry.after = false;
                        if (!p->retry.pending)
                            p->retry.deadline_ns = 0;
                        else
                            rejoin_first_connection(p, service_now);
                        if (p->retry.primary && !p->primary_ref.pool)
                            start_request(p);
                        p->next_service_ns = 0;
                    }
                    if (p->retry.deadline_ns && (opening || !ctx->playback_paused))
                        next_retry = MPMIN(next_retry, service_now + (p->retry.deadline_ns - clock));
                    if (p->retry.resume_ns)
                        next_retry = MPMIN(next_retry, p->retry.resume_ns);
                }
            }
            // The distance is known as soon as the first connection stands.
            if (!p->opening_planned && !p->probed)
                warm_opening(p);
            if (p->beside && p->beside->waiting)
                transfer_tail(p);
            bool look = p->connect_due_ns && service_now >= p->connect_due_ns;
            if (look || service_now >= p->next_service_ns) {
                p->next_service_ns = service_now + RATE_BUCKET_NS;
                p->connect_due_ns = 0;
                if (look)
                    look_at_connects(p, service_now);
                bool doubt = ask_silent_anew(p, service_now);
                if (!doubt)
                    rescue_primary(p, service_now);
                // The reader then asks for these bytes in the usual way.
                if (tail_running(p) && service_now - p->beside->ref.last_progress_ns >=
                    MP_TIME_MS_TO_NS(MPMAX(3000, 6 * shortest_rtt_ms(p))))
                    fail_tail(p);
                if (!doubt)
                    leave_unanswered_connections(p, service_now);
                if (p->dynamic_started) {
                    if (!doubt) {
                        if (p->check_due)
                            check_connections(p);
                        release_queued_connections(p, service_now);
                        rescue_stalled_range(p, service_now);
                    }
                    fill_dynamic(p);
                }
            }
            if (p->connect_due_ns > service_now)
                next_retry = MPMIN(next_retry, p->connect_due_ns);
            if (p->spread_next_ns > service_now) {
                p->next_service_ns = MPMIN(p->next_service_ns, p->spread_next_ns);
                next_retry = MPMIN(next_retry, p->spread_next_ns);
            }
            if (p->refill_rate && p->refill_ns > service_now) {
                p->next_service_ns = MPMIN(p->next_service_ns, p->refill_ns);
                next_retry = MPMIN(next_retry, p->refill_ns);
            }
            // Never enqueue a callback behind a concurrent seek or removal.
            // A failed start can itself request a fallback.
            while (p->deferred) {
                void (*run)(struct priv *) = p->deferred;
                p->deferred = NULL;
                run(p);
            }
        }
        retire_trial_pool(ctx);
        choose_measured_stream(ctx);
        int64_t idle_end = close_idle_connections(ctx, service_now);
        bool resting = !ctx->active_requests && !ctx->preconnects &&
            (!ctx->streams || (ctx->playback_paused && ctx->playback_state.idle));
        ctx->dispatch_ns += mp_time_ns() - dispatch_start;
        // At rest only curl, a retry or the last spare has a deadline.
        // Dispatch, reader demand and unpause interrupt the poll. A wait
        // that runs to its deadline and returns late measures how long this
        // thread waited for a CPU, the jitter a receive buffer must absorb.
        long timeout = -1;
        curl_multi_timeout(ctx->multi, &timeout);
        long trial_timeout = -1;
        if (ctx->trial) {
            curl_multi_timeout(ctx->trial, &trial_timeout);
            if (trial_timeout >= 0)
                timeout = timeout < 0 ? trial_timeout : MPMIN(timeout, trial_timeout);
        }
        int64_t poll_start = mp_time_ns();
        int64_t next = MPMIN(idle_end, next_retry);
        // While old connections wait for a next request, look often enough to
        // notice that the process was frozen meanwhile.
        if (idle_end != INT64_MAX)
            next = MPMIN(next, poll_start + FROZEN_NS);
        if (!resting) {
            next = MPMIN(next, ctx->next_tick_ns);
#if HAVE_SOCKET_PROBES
            next = MPMIN(next, ctx->next_link_sample_ns);
            next = MPMIN(next, ctx->next_socket_sample_ns);
#endif
        }
        // Round up. A zero timeout busy-polls the last fraction of every tick.
        if (timeout < 0)
            timeout = INT_MAX;
        if (next != INT64_MAX)
            timeout = MPMIN(timeout, MPMAX(0, (next - poll_start + 999999) / 1000000));
        for (struct preconnect *pre = ctx->preconnects; pre; pre = pre->next) {
            int64_t wait = preconnect_wait_end(pre) - poll_start;
            // Rounded up: a wait that ends early only spins until the end.
            timeout = MPMIN(timeout, MPMAX(0, wait / 1000000 + 1));
        }
        int64_t deadline = poll_start + timeout * INT64_C(1000000);
        int ready = 0;
        struct curl_waitfd trial_fds[MP_CURL_MAX_SOCKETS];
        unsigned int trial_count = 0;
        if (ctx->trial) {
            CURLMcode wait_result = curl_multi_waitfds(ctx->trial, trial_fds,
                MP_ARRAY_SIZE(trial_fds), &trial_count);
            if (wait_result != CURLM_OK || trial_count > MP_ARRAY_SIZE(trial_fds)) {
                // Descriptor pressure never becomes a busy loop.
                trial_count = 0;
                timeout = MPMIN(timeout, 10);
            }
        }
        due = ctx->pass_ns + timeout * INT64_C(1000000);
        curl_multi_poll(ctx->multi, trial_fds, trial_count, timeout, &ready);
        int64_t poll_end = mp_time_ns();
        ctx->poll_ns += poll_end - poll_start;
        int64_t late = poll_end - deadline;
        if (!ready && late >= 0 && late < FROZEN_NS) {
            int bucket = 0;
            int64_t upper_ns = 0;
            while (late > upper_ns && bucket < MP_ARRAY_SIZE(ctx->lateness_bins) - 1) {
                upper_ns = bucket == 0 ? 1000 : upper_ns * 2;
                bucket++;
            }
            ctx->lateness_bins[bucket]++;
            ctx->lateness_samples++;
            ctx->lateness_window_max_ns = MPMAX(ctx->lateness_window_max_ns, late);
            ctx->recent_lateness_ns = MPMAX(late, ctx->recent_lateness_ns);
            if (late > ctx->peak_lateness_ns)
                ctx->peak_lateness_ns = late;
        }
    }

    while (ctx->preconnects) {
        ctx->preconnects->refused = true; // or nobody learned it: the next player may
        finish_preconnect(ctx, ctx->preconnects, false);
    }
    if (ctx->trial)
        curl_multi_cleanup(ctx->trial);
    MP_THREAD_RETURN();
}

static void mp_curl_destroy(void *ptr)
{
    struct curl_ctx *ctx = ptr;
    mp_dispatch_run(ctx->dispatch, exit_worker, ctx);
    mp_thread_join(ctx->thread);
    // The final dispatch can still be calling curl_multi_wakeup when the
    // worker observes its exit request. Keep its target alive through join.
    if (ctx->multi) {
        curl_multi_cleanup(ctx->multi);
        if (ctx->share)
            release_share();
        curl_global_cleanup();
    }
    mp_mutex_destroy(&ctx->state_lock);
    mp_mutex_destroy(&ctx->watch_lock);
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++)
        talloc_free(ctx->sockets[n].readings);
}

void mp_curl_global_init(struct mpv_global *global)
{
    struct curl_ctx *ctx = talloc_zero(global, struct curl_ctx);
    ctx->hw_aes = detect_hw_aes();
    mp_mutex_init(&ctx->state_lock);
    mp_mutex_init(&ctx->watch_lock);
    talloc_set_destructor(ctx, mp_curl_destroy);
    ctx->dispatch = mp_dispatch_create(ctx);
    // The dispatch wakeup setter is unsynchronized. Install it before
    // publishing the queue, including to a caller that immediately closes.
    CURLcode res = curl_global_init(CURL_GLOBAL_ALL);
    if (res == CURLE_OK) {
        ctx->multi = new_pool();
        if (!ctx->multi) {
            res = CURLE_OUT_OF_MEMORY;
            curl_global_cleanup();
        }
    }
    if (res != CURLE_OK) {
        set_failed(ctx, curl_easy_strerror(res));
    } else {
        curl_multi_setopt(ctx->multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
        mp_dispatch_set_wakeup_fn(ctx->dispatch, curl_wakeup, ctx->multi);
    }

    global->curl = ctx;
    mp_require(!mp_thread_create(&ctx->thread, curl_thread, ctx));
}

void mp_curl_global_uninit(struct mpv_global *global)
{
    TA_FREEP(&global->curl);
}

struct metrics_snapshot {
    struct curl_ctx *ctx;
    struct mp_curl_metrics *metrics;
};

// The active handle registry is owned by the worker and has no playback cap.
// Quadratic de-duplication is only on snapshots, never the body hot path.
static void read_connections(struct curl_ctx *ctx, struct mp_curl_metrics *metrics)
{
    for (struct curl_handle_ref *ref = ctx->handles; ref; ref = ref->next)
        refresh_handle(ref);
    for (struct curl_handle_ref *ref = ctx->handles; ref; ref = ref->next) {
        if (ref->kind == CURL_HANDLE_DYNAMIC) {
            struct dynamic_request *request = (struct dynamic_request *)ref;
            if (request->length > request->fetch_pos)
                metrics->outstanding_range_bytes += request->length - request->fetch_pos;
        }
        if (!ref->connection_id)
            continue;
        metrics->streams_per_connection++;
        bool seen = false;
        for (struct curl_handle_ref *other = ctx->handles; other != ref; other = other->next)
            seen |= other->connection_id == ref->connection_id;
        if (seen)
            continue;
        metrics->physical_connections++;
        if (metrics->num_connections == MP_CURL_MAX_METRIC_CONNECTIONS) {
            metrics->snapshot_truncated = true;
            continue;
        }
        struct mp_curl_connection_metrics *entry = &metrics->connections[metrics->num_connections++];
        *entry = (struct mp_curl_connection_metrics) {
            .id = ref->connection_id,
            .http_version = ref->http_version,
            .udp_drops = -1,
            .receive_buffer = -1,
            .receive_window = -1,
            .unread_bytes = -1, .tcp_bytes_received = -1, .tcp_out_of_order = -1,
            .rtt_ms = -1,
        };
        for (struct curl_handle_ref *other = ref; other; other = other->next)
            entry->active_requests += other->connection_id == entry->id;
        entry->idle_reason = idle_reason(ctx, entry->id, mp_time_ns());
        for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
            struct curl_socket_info *socket = &ctx->sockets[n];
            if (socket->fd != CURL_SOCKET_BAD && socket->connection_id == entry->id) {
                entry->socket_generation = socket->generation;
                entry->http_version = socket->http_version;
                entry->transport = socket->tcp ? 1 : 2;
                entry->udp_drops = socket->udp_drops;
                entry->receive_requested = socket->receive_requested;
                entry->receive_status = socket->receive_status;
                entry->receive_buffer = socket->receive_buffer;
                entry->receive_window = socket->state.link.window;
                entry->tcp_bytes_received = socket->state.received;
#if defined(__linux__)
                // Other systems count bytes.
                entry->tcp_out_of_order = socket->state.link.out_of_order;
#endif
                entry->unread_bytes = socket->state.link.unread;
                entry->rtt_ms = socket->state.rtt_us < 0 ? -1 : socket->state.rtt_us / 1000.0;
                break;
            }
        }
    }
    if (metrics->physical_connections)
        metrics->streams_per_connection /= metrics->physical_connections;
}

static void read_socket_metrics(struct curl_ctx *ctx,
                                struct mp_curl_metrics *metrics)
{
    metrics->tcp_rtt_min_ms = metrics->tcp_rtt_max_ms = -1;
    metrics->max_socket_receive_buffer = -1;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *info = &ctx->sockets[n];
        if (info->fd == CURL_SOCKET_BAD)
            continue;
        // Aggregate socket counts include descriptors outside the snapshot.
        metrics->max_socket_receive_buffer =
            MPMAX(metrics->max_socket_receive_buffer, info->receive_buffer);
        if (info->state.rtt_us >= 0) {
            double rtt_ms = info->state.rtt_us / 1000.0;
            metrics->tcp_rtt_min_ms = metrics->tcp_rtt_min_ms < 0
                ? rtt_ms : MPMIN(metrics->tcp_rtt_min_ms, rtt_ms);
            metrics->tcp_rtt_max_ms = MPMAX(metrics->tcp_rtt_max_ms, rtt_ms);
        }
    }
    metrics->open_sockets = ctx->open_socket_count;
    metrics->snapshot_truncated |= ctx->socket_snapshot_truncated;
    metrics->sockets_opened = ctx->sockets_opened;
    metrics->host_rmem_max = ctx->host_rmem_max;
    metrics->host_autotune_max = ctx->host_autotune_max;
    metrics->hw_aes = ctx->hw_aes;
}

static bool matches_primary_origin(struct priv *p)
{
    struct curl_ctx *ctx = p->ctx;
    char configured[512], actual[512];
    char *effective = NULL;
    curl_easy_getinfo(p->curl, CURLINFO_EFFECTIVE_URL, &effective);
    return ctx->epoch == p->epoch && ctx->configured.primary_origin[0] && effective &&
        canonical_origin(ctx->configured.primary_origin, configured, sizeof(configured)) &&
        canonical_origin(effective, actual, sizeof(actual)) && !strcmp(configured, actual);
}

static void read_metrics(void *arg)
{
    struct metrics_snapshot *snapshot = arg;
    struct curl_ctx *ctx = snapshot->ctx;
    struct mp_curl_metrics *metrics = snapshot->metrics;
    int64_t now = mp_time_ns();
    int64_t cpu = ctx->thread_cpu_ns;
    bool cpu_available = ctx->thread_cpu_started_ns >= 0 && cpu >= ctx->thread_cpu_started_ns;
    double elapsed = ctx->traffic.started_ns
        ? MP_TIME_NS_TO_S(now - ctx->traffic.started_ns) : 0;
    int64_t current = rate_current(&ctx->traffic, now);
    *metrics = (struct mp_curl_metrics) {
        .baseline_raw_bytes = ctx->budget.baseline,
        .allocated_raw_bytes = ctx->budget.raw,
        .reserved_socket_bytes = ctx->budget.sockets,
        .desired_extra_bytes = ctx->budget.desired_extra,
        .committed_extra_bytes = mp_curl_budget_committed(&ctx->budget),
        .active_requests = ctx->active_requests,
        .peak_active_requests = ctx->peak_active_requests,
        .active_streams = atomic_load_explicit(&ctx->active_streams, memory_order_relaxed),
        .peak_active_streams = ctx->peak_active_streams,
        .requests_per_stream = ctx->requests_per_stream,
        .range_bytes = ctx->range_bytes,
        .ring_bytes = ctx->ring_bytes,
        .started_requests = ctx->started_requests,
        .finished_requests = ctx->finished_requests,
        .failed_requests = ctx->failed_requests,
        .retry_attempts = ctx->retry_attempts,
        .competing_requests = ctx->competing_requests,
        .rescues_won = ctx->rescues_won, .rescues_lost = ctx->rescues_lost,
        .received_bytes = ctx->traffic.bytes,
        .average_received_bytes_per_second = elapsed > 0 ? ctx->traffic.bytes / elapsed : 0,
        .peak_received_bytes_per_second = ctx->traffic.peak,
        .current_received_bytes_per_second = current,
        .elapsed_seconds = elapsed,
        .curl_thread_cpu_seconds = cpu_available ? MP_TIME_NS_TO_S(cpu - MPMAX(ctx->thread_cpu_started_ns, 0)) : 0,
        .curl_thread_wall_seconds = MP_TIME_NS_TO_S(now - ctx->thread_started_ns),
        .curl_thread_cpu_available = cpu_available,
        .ring_wait_seconds
        = MP_TIME_NS_TO_S(ctx->ring_wait.active_ns + ctx->ring_wait.users * (now - ctx->ring_wait.active_started_ns)),
        .consumer_wait_seconds = MP_TIME_NS_TO_S(ctx->retired_consumer_wait_ns),
        .head_of_line_seconds = MP_TIME_NS_TO_S(ctx->retired_hol_ns),
        .reorder_wait_seconds = MP_TIME_NS_TO_S(ctx->retired_gap_ns),
        .peak_reorder_bytes = ctx->peak_reorder_bytes,
        .ordered_available_bytes = ctx->ordered_bytes,
        .consumer_delivered_bytes = ctx->delivered_bytes,
        .copy_in_bytes = ctx->copy_in_bytes,
        .body_callbacks = ctx->body_callbacks,
        .worker_iterations = ctx->iterations,
        .coalesced_wakeups = ctx->coalesced_wakeups,
        .head_of_line_events = ctx->hol_events,
        .perform_wall_seconds = MP_TIME_NS_TO_S(ctx->perform_ns),
        .dispatch_wall_seconds = MP_TIME_NS_TO_S(ctx->dispatch_ns),
        .poll_wall_seconds = MP_TIME_NS_TO_S(ctx->poll_ns),
        .callback_time_included = true,
        .playback_epoch = ctx->epoch,
        .stale_controls = ctx->stale_controls,
        .rejected_controls = ctx->rejected_controls,
        .background_network = ctx->background_network,
        .declared_bitrate = ctx->declared_bitrate,
        .playback_state_updates = ctx->state_updates,
        .playback_buffer_seconds = ctx->buffer_seconds,
        .playback_demand_bitrate = MPMAX(0, ctx->media_bitrate),
        .playback_user_paused = ctx->playback_paused,
        .recent_lateness_ms = ctx->recent_lateness_ns / 1e6,
        .peak_lateness_ms = ctx->peak_lateness_ns / 1e6,
        .lateness_p50_ms = ctx->lateness_p50_ms,
        .lateness_p99_ms = ctx->lateness_p99_ms,
        .lateness_available = ctx->lateness_available,
        .selected_requests = ctx->selected_requests,
        .ttfb_ms = ctx->ttfb_ms,
        .capacity_bytes_per_second = ctx->capacity,
        .capacity_samples = ctx->capacity_samples,
        .stream_id = ctx->stream_id,
    };
    mp_mutex_lock(&ctx->state_lock);
    metrics->consumer_cpu_seconds = MP_TIME_NS_TO_S(ctx->retired_consumer_cpu_ns);
    metrics->consumer_cpu_available = ctx->consumer_cpu_seen && !ctx->consumer_cpu_incomplete;
    for (int n = 0; n < MP_CURL_MAX_CONSUMERS; n++) {
        if (!ctx->consumer_cpu[n].users)
            continue;
        metrics->consumer_cpu_seconds += MP_TIME_NS_TO_S(ctx->consumer_cpu[n].total_ns);
        metrics->consumer_cpu_available &= ctx->consumer_cpu[n].valid;
    }
    metrics->snapshot_truncated |= ctx->consumer_snapshot_truncated;
    mp_mutex_unlock(&ctx->state_lock);
    snapshot_origins(metrics, now);
    read_socket_metrics(ctx, metrics);
    read_connections(ctx, metrics);
    ctx->recent_lateness_ns = 0;
    memcpy(metrics->protocols, ctx->protocol_metrics, sizeof(metrics->protocols));
    for (int n = 0; n < 3; n++) {
        metrics->protocols[n].http_version = n == 0 ? 11 : n == 1 ? 20 : 30;
        metrics->protocols[n].ordered_bytes = ctx->protocol_ordered[n];
    }
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        mp_mutex_lock(&p->mtx);
        now = mp_time_ns();
        uint64_t readable = stream_readable(p);
        uint64_t retained = p->count + p->queued_bytes;
        uint64_t reorder = stream_reorder(p);
        if (p->stream_id == ctx->stream_id)
            metrics->range_grant_bytes = p->range_grant;
        metrics->readable_bytes += readable;
        metrics->retained_bytes += retained;
        metrics->reorder_bytes += reorder;
        metrics->consumer_delivered_bytes += p->delivered_bytes;
        metrics->coalesced_wakeups += p->coalesced_wakeups;
        metrics->head_of_line_events += p->hol_events;
        metrics->consumer_wait_seconds += MP_TIME_NS_TO_S(
            p->consumer_wait_ns + (p->consumer_wait_started_ns ? now - p->consumer_wait_started_ns : 0));
        metrics->head_of_line_seconds += MP_TIME_NS_TO_S(p->hol_ns + (p->hol_started_ns ? now - p->hol_started_ns : 0));
        metrics->reorder_wait_seconds += MP_TIME_NS_TO_S(p->gap_ns + (p->gap_started_ns ? now - p->gap_started_ns : 0));
        if (p->gap_started_ns)
            metrics->oldest_gap_seconds = MPMAX(metrics->oldest_gap_seconds, MP_TIME_NS_TO_S(now - p->gap_started_ns));
        if (metrics->num_streams < MP_CURL_MAX_METRIC_STREAMS) {
            metrics->streams[metrics->num_streams++] = (struct mp_curl_stream_metrics) {
                .id = p->stream_id,
                .effective_http_version = p->evidence_http ? p->evidence_http : p->primary_ref.http_version,
                .http_fallbacks = p->http_fallbacks,
                .urgency = p->urgency,
                .udp_requested = p->udp_requested,
                .udp_effective = p->udp_effective,
                .last_reason = p->last_reason,
                .controller_state = p->controller.state,
                .readable_bytes = readable,
                .retained_bytes = retained,
                .reorder_bytes = reorder,
                .prefix_publication_available = p->validator != NULL,
            };
        } else {
            metrics->snapshot_truncated = true;
        }
        mp_mutex_unlock(&p->mtx);
    }
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        if (p->stream_id != ctx->stream_id)
            continue;
        metrics->primary_origin_match = matches_primary_origin(p);
        for (int n = 0; n < p->opts->parallel_requests; n++) {
            const struct mp_curl_count_evidence *e = &p->controller.counts[n];
            if (!e->playback_samples || metrics->num_samples >= MP_CURL_MAX_SAMPLES)
                continue;
            metrics->samples[metrics->num_samples++] = (struct mp_curl_sample){
                .requests = n + 1, .http_version = e->profile.http_version,
                .range_bytes = e->profile.range_bytes, .ordered_bps = e->capacity,
                .demand_bps = e->demand_bps,
                .winner = p->controller.preferred == n + 1 && e->demand_bps > 0 &&
                          e->capacity >= e->demand_bps / 8 && !p->opts->fixed_requests &&
                          (e->profile.http_version == 11 || e->profile.connections == 1),
                .ttfb_ms = p->ttfb_ms, .updated_ms = e->updated_ms,
                .path_rtt_ms = shortest_rtt_ms(p),
                .source = 2, .samples = e->playback_samples,
            };
        }
    }
    metrics->copy_out_bytes = metrics->consumer_delivered_bytes;
    for (int n = 0; n < MP_CURL_MAX_LANES; n++) {
        struct curl_rate *lane = &ctx->lanes[n];
        double active = MP_TIME_NS_TO_S(lane->active_ns +
            lane->users * (now - lane->active_started_ns));
        int64_t lane_current = rate_current(lane, now);
        metrics->lanes[n] = (struct mp_curl_lane_metrics) {
            .received_bytes = lane->bytes,
            .active_seconds = active,
            .average_bytes_per_second = active > 0 ? lane->bytes / active : 0,
            .current_bytes_per_second = lane_current,
            .peak_bytes_per_second = lane->peak,
            .capacity_bytes_per_second = ctx->lane_capacity[n],
            .samples = ctx->lane_samples[n],
        };
        metrics->concurrency[n] = ctx->concurrency[n];
    }
}

bool mp_curl_get_metrics(struct mpv_global *global,
                         struct mp_curl_metrics *metrics)
{
    if (!global || !global->curl || !metrics)
        return false;
    struct metrics_snapshot snapshot = {global->curl, metrics};
    mp_dispatch_run(global->curl->dispatch, read_metrics, &snapshot);
    return true;
}

struct links_snapshot {
    struct curl_ctx *ctx;
    struct mp_curl_links *links;
};

static void read_links(void *arg)
{
    struct links_snapshot *snapshot = arg;
    struct curl_ctx *ctx = snapshot->ctx;
    struct mp_curl_links *links = snapshot->links;
    int64_t now = mp_time_ns();
    links->now_us = now / 1000;
    links->trial = ctx->last_trial;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *info = &ctx->sockets[n];
        if (!info->num_readings ||
            (info->fd == CURL_SOCKET_BAD && now - info->closed_ns > MP_TIME_S_TO_NS(5)))
            continue;
        struct mp_curl_link link = {
            .socket_generation = info->generation, .path = info->path,
            .num_readings = info->num_readings,
            .readings = talloc_array(links, struct mp_curl_link_reading, info->num_readings),
        };
        int first = info->next_reading - info->num_readings + MP_CURL_LINK_READINGS;
        for (int i = 0; i < info->num_readings; i++)
            link.readings[i] = info->readings[(first + i) % MP_CURL_LINK_READINGS];
        MP_TARRAY_APPEND(links, links->links, links->num_links, link);
    }
}

struct mp_curl_links *mp_curl_get_links(void *talloc_ctx, struct mpv_global *global)
{
    if (!global || !global->curl)
        return NULL;
    struct mp_curl_links *links = talloc_zero(talloc_ctx, struct mp_curl_links);
    struct links_snapshot snapshot = {global->curl, links};
    mp_dispatch_run(global->curl->dispatch, read_links, &snapshot);
    return links;
}

struct socket_call {
    struct curl_ctx *ctx;
    int64_t generation, path;
    struct socket_watch watch;
    struct sockaddr_storage local, peer;
    unsigned length; // of both; 0: no probe now
    struct curl_probes *probes;
    bool answered, cancelled;
};

static struct curl_socket_info *find_socket(struct socket_call *call)
{
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        if (call->generation > 0 && call->ctx->sockets[n].generation == call->generation)
            return &call->ctx->sockets[n];
    }
    return NULL;
}

static void begin_trace(void *arg)
{
    struct socket_call *call = arg;
    struct curl_ctx *ctx = call->ctx;
    struct curl_socket_info *info = find_socket(call);
    int64_t now = mp_time_ns();
    // Five hundred looks cost a few milliseconds of CPU. Once a second is
    // enough for any decision, whoever asks.
    if (!info || !info->tcp || info->fd == CURL_SOCKET_BAD ||
        (info->traced_ns && now - info->traced_ns < MP_TIME_S_TO_NS(1)))
        return;
    info->traced_ns = now;
    call->path = info->path;
    call->watch.fd = info->fd;
    mp_mutex_lock(&ctx->watch_lock);
    call->watch.next = ctx->watches;
    ctx->watches = &call->watch;
    mp_mutex_unlock(&ctx->watch_lock);
}

bool mp_curl_trace_arrivals(struct mpv_global *global, int64_t socket_generation,
                            struct mp_cancel *cancel, struct mp_curl_arrivals *arrivals)
{
    if (!global || !global->curl)
        return false;
    struct curl_ctx *ctx = global->curl;
    struct socket_call call = {
        .ctx = ctx, .generation = socket_generation, .watch.fd = CURL_SOCKET_BAD,
    };
    mp_dispatch_run(ctx->dispatch, begin_trace, &call);
    // Only this thread adds or removes its own watch, so ask the list, not
    // the descriptor: the socket may be closed again already.
    mp_mutex_lock(&ctx->watch_lock);
    struct socket_watch *watch = ctx->watches;
    while (watch && watch != &call.watch)
        watch = watch->next;
    mp_mutex_unlock(&ctx->watch_lock);
    if (!watch)
        return false;
    bool ok = mp_curl_trace_socket(&ctx->watch_lock, &call.watch.fd, cancel, arrivals);
    arrivals->path = call.path;
    mp_mutex_lock(&ctx->watch_lock);
    struct socket_watch **link = &ctx->watches;
    while (*link != &call.watch)
        link = &(*link)->next;
    *link = call.watch.next;
    mp_mutex_unlock(&ctx->watch_lock);
    return ok;
}

// What the busiest lane does, unless another is held back for want of room.
static enum mp_curl_idle path_state(struct curl_ctx *ctx, int64_t path, int64_t now)
{
    enum mp_curl_idle state = MP_CURL_CLOSED;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *info = &ctx->sockets[n];
        if (info->path != path || info->fd == CURL_SOCKET_BAD || !info->connection_id)
            continue;
        enum mp_curl_idle lane = idle_reason(ctx, info->connection_id, now);
        if (lane == MP_CURL_PAUSED_FULL || lane == MP_CURL_PAUSED_HTTP2)
            return lane;
        state = MPMIN(state, lane);
    }
    return state;
}

// What is known of this server. NULL if there is no room to remember it: only
// one that was left alone for a minute makes way, the longest forgotten first.
static struct curl_probes *find_probes(const struct curl_socket_info *info, int64_t now)
{
    struct curl_probes *oldest = &probed[0];
    for (int n = 0; n < MP_ARRAY_SIZE(probed); n++) {
        struct curl_probes *probes = &probed[n];
        if (probes->family == info->family && probes->port == info->peer_port &&
            !memcmp(probes->address, info->peer_address, 16))
            return probes;
        if (probes->next_ns < oldest->next_ns)
            oldest = probes;
    }
    if (oldest->next_ns && now - oldest->next_ns < MP_TIME_S_TO_NS(60))
        return NULL;
    *oldest = (struct curl_probes){.family = info->family, .port = info->peer_port};
    memcpy(oldest->address, info->peer_address, 16);
    return oldest;
}

static void begin_probe(void *arg)
{
    struct socket_call *call = arg;
    struct curl_ctx *ctx = call->ctx;
    const struct curl_socket_info *info = find_socket(call);
    int64_t now = mp_time_ns();
    if (!info || !info->tcp || info->fd == CURL_SOCKET_BAD || !info->path)
        return;
    if (probe_running || ctx->configured.suspend_retries || path_state(ctx, info->path, now) > MP_CURL_GAP)
        return;
    struct curl_probes *probes = find_probes(info, now);
    int64_t oldest = probes ? probes->started_ns[probes->next] : 0;
    if (!probes || probes->failures >= MP_CURL_PROBE_FAILURES || now < probes->next_ns ||
        (oldest && now - oldest < MP_TIME_S_TO_NS(60)))
        return;
#if defined(_WIN32)
    int length = sizeof(call->local);
#else
    socklen_t length = sizeof(call->local);
#endif
    if (getsockname(info->fd, (struct sockaddr *)&call->local, &length) || length != info->peer_length)
        return;
    call->peer = info->peer;
    call->path = info->path;
    call->length = length;
    call->probes = probes;
    probe_running = true;
    probes->started_ns[probes->next] = now;
    probes->next = (probes->next + 1) % MP_CURL_PROBES_PER_MINUTE;
    // Two in each look of two seconds. The host's own pace makes it uneven.
    probes->next_ns = now + MP_TIME_MS_TO_NS(700);
}

static void end_probe(void *arg)
{
    struct socket_call *call = arg;
    struct curl_probes *probes = call->probes;
    probe_running = false;
    if (call->answered)
        probes->failures = 0;
    if (call->answered || call->cancelled)
        return;
    // Where the film's own data stopped as well, nobody refused anything.
    bool refused = path_state(call->ctx, call->path, mp_time_ns()) == MP_CURL_READING;
    probes->failures = MPMIN(probes->failures + 1, MP_CURL_PROBE_FAILURES - !refused);
    // The server may not want more connections: 10 s, then 20.
    probes->next_ns = mp_time_ns() + MP_TIME_S_TO_NS(10) * probes->failures;
}

bool mp_curl_probe_connect(struct mpv_global *global, int64_t socket_generation,
                           struct mp_cancel *cancel, struct mp_curl_connect_probe *probe)
{
    if (!global || !global->curl)
        return false;
    struct socket_call call = {.ctx = global->curl, .generation = socket_generation};
    mp_mutex_lock(&probed_lock);
    mp_dispatch_run(global->curl->dispatch, begin_probe, &call);
    mp_mutex_unlock(&probed_lock);
    if (!call.length)
        return false;
    bool ok = mp_curl_probe_address((struct sockaddr *)&call.local, (struct sockaddr *)&call.peer,
                                    call.length, cancel, probe);
    probe->path = call.path;
    call.answered = ok && probe->delay_us >= 0;
    call.cancelled = mp_cancel_test(cancel);
    mp_mutex_lock(&probed_lock);
    mp_dispatch_run(global->curl->dispatch, end_probe, &call);
    mp_mutex_unlock(&probed_lock);
    return ok;
}

struct curl_control {
    struct curl_ctx *ctx;
    struct mp_curl_control control;
    bool ok;
};

static void set_playback_paused(struct curl_ctx *ctx, bool paused)
{
    if (ctx->playback_paused != paused) {
        int64_t now = mp_time_ns();
        if (paused) {
            ctx->pause_started_ns = now;
        } else {
            ctx->paused_ns += now - ctx->pause_started_ns;
        }
        ctx->pause_serial++;
    }
    ctx->playback_paused = paused;
}

// Average demand implied by the facts, best first: what is delivered, then
// the original only when the original is what is delivered.
static double declared_demand(const struct mp_curl_control *c)
{
    if (c->delivery_bitrate > 0)
        return c->delivery_bitrate;
    if (c->delivery_size > 0 && c->delivery_duration > 0)
        return c->delivery_size * 8.0 / c->delivery_duration;
    if (c->direct_file && c->source_bitrate > 0)
        return c->source_bitrate;
    if (c->direct_file && c->source_size > 0 && c->source_duration > 0)
        return c->source_size * 8.0 / c->source_duration;
    return 0;
}

// A conversion can advertise its ceiling. Only the size and duration
// of the delivered file tell us what it actually costs on average.
static double file_average(const struct curl_ctx *ctx)
{
    const struct mp_curl_control *c = &ctx->configured;
    if (c->direct_file && ctx->declared_bitrate > 0)
        return ctx->declared_bitrate;
    if (c->delivery_size > 0 && c->delivery_duration > 0)
        return c->delivery_size * 8.0 / c->delivery_duration;
    return ctx->file_bitrate;
}

// A demuxer can report a lower rate before the first picture. For a
// conversion with only a declared ceiling, keep the opening plan until
// two seconds of observed demand are available, even if a header arrived.
static double demand_floor(const struct curl_ctx *ctx, int64_t now)
{
    const struct mp_curl_control *c = &ctx->configured;
    double average = file_average(ctx);
    if (!c->direct_file && !(c->delivery_size > 0 && c->delivery_duration > 0) &&
        (!ctx->demand_started_ns || now - ctx->demand_started_ns < MP_TIME_S_TO_NS(2)))
        return MPMAX(average, ctx->declared_bitrate);
    return average;
}

// Only the host knows when unrelated traffic should invalidate a sample.
// Another core may be paused with a full ring, or on a different link.
static void set_background_network(struct curl_ctx *ctx, bool active)
{
    if (ctx->background_network != active)
        ctx->pause_serial++; // evidence straddling the change is invalid
    ctx->background_network = active;
}

static void set_control(void *arg)
{
    struct curl_control *call = arg;
    struct curl_ctx *ctx = call->ctx;
    const struct mp_curl_control *c = &call->control;
    call->ok = true;
    if (c->op == 0) {
        if (c->epoch < ctx->epoch) {
            ctx->stale_controls++;
            call->ok = false;
        } else if (c->epoch == ctx->epoch) {
            call->ok = false;
            ctx->rejected_controls++;
        } else {
            ctx->epoch = c->epoch;
            ctx->demand_started_ns = ctx->demand_window_ns = 0;
            ctx->demand_ewma = ctx->recent_demand = ctx->video_bitrate = 0;
            ctx->budget.desired_extra = 0;
            ctx->configured = *c;
            ctx->file_bitrate = 0;
            ctx->declared_bitrate = declared_demand(c);
            ctx->media_bitrate = MPMAX(ctx->observed_bitrate, ctx->declared_bitrate);
            set_background_network(ctx, false);
        }
    } else if (c->epoch != ctx->epoch) {
        ctx->stale_controls++;
        call->ok = false;
    } else {
        ctx->configured.app_hidden = c->app_hidden;
        ctx->configured.suspend_retries = c->suspend_retries;
        // A grant changes admission, not the connection pool. Outstanding
        // ranges and sockets stay charged until they actually release space.
        // A larger allowance can make a rejected UDP buffer affordable.
        if ((uint64_t)c->joint_extra_grant > ctx->budget.desired_extra) {
            for (struct priv *p = ctx->streams; p; p = p->metric_next)
                p->udp_limited = p->auto_h3_refused = false;
        }
        bool more = (uint64_t)c->joint_extra_grant > ctx->budget.desired_extra;
        ctx->budget.desired_extra = c->joint_extra_grant;
        // The player can lend after the first answer. Ask at once for what
        // the picture needs beyond the ring, and not when the ring is read.
        for (struct priv *p = ctx->streams; more && p; p = p->metric_next) {
            p->next_service_ns = 0;
            if (p->range_grant && p->dynamic_started && !p->request_start && !ctx->state_updates)
                plan_restart(p);
        }
        set_background_network(ctx, c->background_network);
    }
}

// Take the player's latest state. Demand is the larger of observed
// consumption and the declared media bitrate: a short demuxer window can
// read below a file's average. A user pause is not a cache pause.
static void apply_playback_state(struct curl_ctx *ctx)
{
    mp_mutex_lock(&ctx->state_lock);
    bool fresh = ctx->state_pending;
    struct mp_curl_playback_state state = ctx->pending_state;
    ctx->state_pending = false;
    mp_mutex_unlock(&ctx->state_lock);
    if (!fresh)
        return;
    ctx->state_updates++;
    if (state.seeking != ctx->playback_seeking)
        ctx->pause_serial++; // a seek invalidates in-flight capacity evidence
    ctx->playback_seeking = state.seeking;
    set_playback_paused(ctx, state.user_paused);
    ctx->playback_state = state;
    if (state.restart_complete && !state.seeking && !state.paused_for_cache) {
        for (struct priv *p = ctx->streams; p; p = p->metric_next) {
            // Bytes still in curl cannot have reached the decoder.
            // Keep the cost of preroll and downstream queues on this file.
            if (p->seek_pending && p->restart_end && !state.eof && state.fw_bytes > 0) {
                mp_mutex_lock(&p->mtx);
                uint64_t used = p->delivered_bytes - p->seek_reader_start;
                mp_mutex_unlock(&p->mtx);
                if (used > (uint64_t)state.fw_bytes)
                    p->decoder_bytes = MPMIN(used - state.fw_bytes, ctx->budget.baseline + ctx->budget.desired_extra);
            }
            p->restart_end = 0;
            p->seek_pending = false;
            if (!state.user_paused && !state.eof)
                p->played = true;
        }
    }
    ctx->buffer_seconds = MPMAX(0, state.buffer_seconds);
    // Sound alone out of a film file still loads the pictures with it.
    double speed = MPMAX(0, state.speed);
    if (state.video_bitrate >= 0 && speed > 0)
        ctx->video_bitrate = state.video_bitrate / speed;
    double observed = MPMAX(0, state.audio_bitrate) + ctx->video_bitrate * speed;
    int64_t now = mp_time_ns();
    if (observed > 0 && isfinite(observed)) {
        if (!ctx->demand_started_ns) {
            ctx->demand_started_ns = ctx->demand_window_ns = now;
            ctx->demand_ewma = observed;
        } else {
            ctx->demand_ewma += (1 - exp(-.25 / 5)) * (observed - ctx->demand_ewma);
        }
        if (now - ctx->demand_window_ns >= MP_TIME_S_TO_NS(1)) {
            ctx->recent_demand = observed;
            ctx->demand_window_ns = now;
        } else {
            ctx->recent_demand = MPMAX(ctx->recent_demand, observed);
        }
    }
    ctx->observed_bitrate = observed;
    // Keyframe intervals measure media time even during a cache pause.
    // Use the first one immediately. A quiet scene must not erase the
    // average demand known from the host or the file header.
    double floor_rate = demand_floor(ctx, now) * (speed > 0 ? speed : 1);
    ctx->media_bitrate = MPMAX(floor_rate, MPMAX(ctx->demand_ewma, ctx->recent_demand));
}

void mp_curl_set_playback_state(struct mpv_global *global,
                                const struct mp_curl_playback_state *state)
{
    if (!global || !global->curl)
        return;
    struct curl_ctx *ctx = global->curl;
    mp_mutex_lock(&ctx->state_lock);
    bool wake = state->user_paused != ctx->pending_state.user_paused ||
        (state->user_paused && state->idle != ctx->pending_state.idle);
    ctx->pending_state = *state;
    ctx->state_pending = true;
    mp_mutex_unlock(&ctx->state_lock);
    if (wake && ctx->multi)
        curl_multi_wakeup(ctx->multi);
}

bool mp_curl_has_streams(struct mpv_global *global)
{
    return global && global->curl &&
           atomic_load_explicit(&global->curl->active_streams,
                                memory_order_relaxed) > 0;
}

struct ordered_snapshot {
    struct curl_ctx *ctx;
    struct mp_curl_ordered value;
};

static void read_ordered(void *arg)
{
    struct ordered_snapshot *s = arg;
    struct curl_ctx *ctx = s->ctx;
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        if (p->stream_id == ctx->stream_id) {
            double rtt = shortest_rtt_ms(p);
            mp_mutex_lock(&p->mtx);
            s->value = (struct mp_curl_ordered) {
                .stream_id = p->stream_id,
                .bytes = p->total_ordered,
                .reordered = stream_reorder(p),
                .bitrate = ctx->declared_bitrate,
                .nearby = rtt > 0 && rtt < 100,
            };
            mp_mutex_unlock(&p->mtx);
            break;
        }
    }
}

struct mp_curl_ordered mp_curl_get_ordered(struct mpv_global *global)
{
    struct ordered_snapshot s = {.ctx = global->curl};
    if (mp_curl_has_streams(global))
        mp_dispatch_run(s.ctx->dispatch, read_ordered, &s);
    return s.value;
}

double mp_curl_restart_guard(struct mpv_global *global)
{
    struct curl_ctx *ctx = global->curl;
    return ctx && atomic_load(&ctx->active_streams) == 1
        ? atomic_load(&ctx->restart_guard_ms) / 1000.0 : 0;
}

bool mp_curl_set_control(struct mpv_global *global,
                         const struct mp_curl_control *control)
{
    if (!global || !global->curl)
        return false;
    struct curl_control call = { .ctx = global->curl, .control = *control };
    mp_dispatch_run(global->curl->dispatch, set_control, &call);
    return call.ok;
}

struct preconnect_call {
    struct curl_ctx *ctx;
    struct mpv_global *global;
    char origin[512];
    bool allow_home;
    double check_ms; // how long to wait for a further connection, if only for that
};

static int preconnect_ready_cb(void *clientp, char *primary_ip, char *local_ip,
                               int primary_port, int local_port)
{
    struct preconnect *pre = clientp;
    if (!pre->allow_home &&
        check_peer(pre->ref.handle, primary_ip, local_ip, primary_port, local_port) != CURL_PREREQFUNC_OK)
        return CURL_PREREQFUNC_ABORT;
    pre->ready_ns = mp_time_ns();
    return CURL_PREREQFUNC_OK;
}

static void start_preconnect(void *arg)
{
    struct preconnect_call *call = arg;
    struct curl_ctx *ctx = call->ctx;
    if (ctx->exit || !ctx->multi || atomic_load_explicit(&ctx->failed, memory_order_relaxed))
        return;
    // The first request of a load can use one connection, so one is opened.
    if (!call->check_ms && find_preconnect(ctx, call->origin))
        return;
    struct preconnect *pre = talloc_zero(NULL, struct preconnect);
    struct mp_network_opts *net = mp_get_config_group(pre, call->global, &mp_network_conf);
    struct curl_opts *opts = mp_get_config_group(pre, call->global, &curl_conf);
    // Without this stream, loads are FFmpeg's and never look in this pool.
    CURL *c = opts->enabled ? curl_easy_init() : NULL;
    if (!c) {
        talloc_free(pre);
        return;
    }
    pre->ref.kind = CURL_HANDLE_PRECONNECT;
    pre->ref.handle = c;
    pre->ctx = ctx;
    pre->allow_home = call->allow_home && opts->allow_home;
    snprintf(pre->origin, sizeof(pre->origin), "%s", call->origin);
    pre->started_ns = mp_time_ns();
    pre->check = call->check_ms > 0;

    // libcurl never reuses a connection made by CURLOPT_CONNECT_ONLY, so this
    // is a real request: a HEAD for the origin's root, whose reply is dropped.
    curl_easy_setopt(c, CURLOPT_URL, pre->origin);
    curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_PRIVATE, &pre->ref);
    curl_easy_setopt(c, CURLOPT_PREREQFUNCTION, preconnect_ready_cb);
    curl_easy_setopt(c, CURLOPT_PREREQDATA, pre);
    long version = base_http_version(pre->origin, origin_limit(pre->origin, 0));
    curl_easy_setopt(c, CURLOPT_HTTP_VERSION, version);
    curl_easy_setopt(c, CURLOPT_ALTSVC_CTRL, 0L);
    curl_easy_setopt(c, CURLOPT_HSTS_CTRL, (long)CURLHSTS_ENABLE);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    // A load for this origin waits for this request, so it gives up sooner
    // than a load would: the load then connects for itself, with its own limits.
    double patience = MPMIN(opts->connect_timeout, 10) * 1000;
    if (pre->check) {
        patience = MPMIN(patience, call->check_ms);
        curl_easy_setopt(c, CURLOPT_FRESH_CONNECT, 1L);
    }
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, (long)patience);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 5L);
    apply_connection_identity(c, call->global, net, ctx->hw_aes);
    curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, open_preconnect_socket_cb);
    curl_easy_setopt(c, CURLOPT_OPENSOCKETDATA, pre);
#if HAVE_SOCKET_PROBES
    curl_easy_setopt(c, CURLOPT_CLOSESOCKETFUNCTION, close_socket_cb);
    curl_easy_setopt(c, CURLOPT_CLOSESOCKETDATA, ctx);
#endif
    if (ctx->share)
        curl_easy_setopt(c, CURLOPT_SHARE, ctx->share);
    if (curl_multi_add_handle(ctx->multi, c) != CURLM_OK) {
        curl_easy_cleanup(c);
        talloc_free(pre);
        return;
    }
    ctx->idle_since_ns = 0;
    pre->next = ctx->preconnects;
    ctx->preconnects = pre;
}

// A line that was silent for a few seconds looks like a server that lets in
// one connection. So open one more, without a request for the film, while the
// first one delivers. The film may end meanwhile.
static void check_connections(struct priv *p)
{
    struct curl_ctx *ctx = p->ctx;
    p->check_due = false;
    p->checked_ns = mp_time_ns();
    for (struct preconnect *pre = ctx->preconnects; pre; pre = pre->next) {
        if (pre->check && !strcmp(pre->origin, p->origin))
            return;
    }
    struct preconnect_call call = {
        .ctx = ctx, .global = p->global, .allow_home = p->opts->allow_home,
        // The line works now, so this is a matter of round trips.
        .check_ms = MPMAX(3000, 12 * p->connect_rtt_ms),
    };
    snprintf(call.origin, sizeof(call.origin), "%s", p->origin);
    // Room beside the first one, or curl closes that to make some.
    curl_multi_setopt(ctx->multi, CURLMOPT_MAXCONNECTS, 64L);
    start_preconnect(&call);
}

bool mp_curl_preconnect(struct mpv_global *global, const char *url, bool allow_home)
{
    if (!global || !global->curl)
        return false;
    struct preconnect_call *call = talloc_zero(NULL, struct preconnect_call);
    call->ctx = global->curl;
    call->global = global;
    call->allow_home = allow_home;
    if (!canonical_origin(url, call->origin, sizeof(call->origin))) {
        talloc_free(call);
        return false;
    }
    mp_dispatch_enqueue_autofree(global->curl->dispatch, start_preconnect, call);
    return true;
}

// Curl callbacks

static bool is_http_success(long resp)
{
    return resp >= 200 && resp < 300;
}

// The curl thread writes only to free ring space. A staged suffix stays
// invisible until ring_commit advances the tail under p->mtx.
static void ring_store(struct priv *p, size_t at, const char *data, size_t len)
{
    size_t tail_chunk = MPMIN(p->buffer_size - at, len);
    memcpy(p->buffer + at, data, tail_chunk);
    memcpy(p->buffer, data + tail_chunk, len - tail_chunk);
}

static void ring_commit(struct priv *p, size_t len)
{
    p->tail = (p->tail + len) % p->buffer_size;
    p->count += len;
    p->ctx->copy_in_bytes += len;
    p->ctx->ordered_bytes += len;
    p->total_ordered += len;
    p->ctx->protocol_ordered[protocol_index(p->primary_ref.http_version)] += len;
}

static void ring_write(void *ctx, const char *data, size_t len)
{
    struct priv *p = ctx;
    ring_store(p, p->tail, data, len);
    ring_commit(p, len);
}

// Called per chunk of body data.
static size_t write_callback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    struct priv *p = userdata;
    size_t bytes = size * nmemb;
    p->ctx->body_callbacks++;

    // Reject error bodies and servers that returned the wrong byte range,
    // including a chunked range reply longer than the range.
    if (!p->response_ok
        || (p->reply_ranged && p->primary_end && bytes > p->primary_end - p->request_start - p->request_received)) {
        return CURL_WRITEFUNC_ERROR;
    }

    if (atomic_load_explicit(&p->aborted, memory_order_relaxed))
        return CURL_WRITEFUNC_ERROR;
    // libcurl replays a paused body callback. Account the fresh download at
    // first arrival (including a chunk that cannot enter the ring yet), never
    // the replay or the later ordered-buffer memcpy.
    int64_t now = p->paused_bytes ? mp_time_ns() : record_received_bytes(&p->primary_ref, bytes);

    mp_mutex_lock(&p->mtx);

    if (p->buffer_size - p->count < bytes) {
        // No room in the buffer. Pause the transfer and wait for the consumer.
        learning_tick(p, now);
        begin_ring_wait(p, now);
        p->paused = true;
        p->paused_bytes = bytes;
        p->primary_ref.blocked = true;
        MP_TRACE(p, "pausing curl transfer, buffer full (%zu bytes)\n", p->count);
        mp_mutex_unlock(&p->mtx);
        return CURL_WRITEFUNC_PAUSE;
    }

    mp_icy_process(p->icy, ptr, bytes, ring_write, p);
    update_gap(p, now);

    p->paused = false;
    retry_succeeded(p, &p->retry.primary);
    p->request_received += bytes;
    p->paused_bytes = 0;

    if (p->consumer_waiting)
        mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);

    return bytes;
}

static int xferinfo_callback(void *userdata, curl_off_t dl_total, curl_off_t dl_now,
                             curl_off_t ul_total, curl_off_t ul_now)
{
    struct priv *p = userdata;
    return atomic_load_explicit(&p->aborted, memory_order_relaxed);
}

static int64_t parse_content_range_total(const char *value)
{
    if (!value)
        return -1;
    bstr after;
    if (!bstr_split_tok(bstr0(value), "/", &(bstr){0}, &after))
        return -1;
    bstr rest;
    long long total = bstrtoll(after, &rest, 10);
    return (rest.len == 0 && total > 0) ? (int64_t)total : -1;
}

// Unsigned decimal below INT64_MAX, so that an inclusive end can always be
// made exclusive and compared with signed sizes.
static bool eat_offset(bstr *s, uint64_t *out)
{
    uint64_t v = 0;
    int digits = 0;
    while (digits < s->len && mp_isdigit(s->start[digits])) {
        unsigned d = s->start[digits] - '0';
        if (v > (INT64_MAX - 1 - d) / 10)
            return false;
        v = v * 10 + d;
        digits++;
    }
    if (!digits)
        return false;
    *s = bstr_cut(*s, digits);
    *out = v;
    return true;
}

// "bytes <first>-<last>/<total>" where <total> may be "*". end is exclusive;
// total is -1 when unknown.
static bool parse_content_range(const char *value, uint64_t *start,
                                uint64_t *end, int64_t *total)
{
    bstr s = bstr_strip(bstr0(value));
    uint64_t first, last, size = 0;
    bool unknown_size = false;
    if (!bstr_eatstart0(&s, "bytes") || !s.len || s.start[0] != ' ')
        return false;
    s = bstr_lstrip(s);
    if (!eat_offset(&s, &first) || !bstr_eatstart0(&s, "-") ||
        !eat_offset(&s, &last) || !bstr_eatstart0(&s, "/"))
        return false;
    if (bstr_eatstart0(&s, "*")) {
        unknown_size = true;
    } else if (!eat_offset(&s, &size) || last >= size) {
        return false;
    }
    if (s.len || last < first)
        return false;
    *start = first;
    *end = last + 1;
    *total = unknown_size ? -1 : (int64_t)size;
    return true;
}

// As parse_content_range(), but the total size must be stated.
static bool parse_exact_content_range(const char *value, uint64_t *start,
                                      uint64_t *end, int64_t *total)
{
    return parse_content_range(value, start, end, total) && *total > 0;
}

// Extend the contiguous published prefix of the queue. Called with mtx held.
static uint64_t advance_ordered(struct priv *p)
{
    uint64_t before = p->ordered_pos;
    for (int n = 0; n < p->range_count; n++) {
        struct range_desc *range =
            &p->ranges[(p->range_head + n) % p->num_ranges];
        if (range->end <= p->ordered_pos)
            continue;
        if (range->start > p->ordered_pos)
            break;
        p->ordered_pos = range->start + range->published;
        p->ctx->protocol_ordered[range->protocol_index] += p->ordered_pos - MPMAX(before, range->start);
        if (!range->complete)
            break;
    }
    return p->ordered_pos - before;
}

// Strong validators authorize prefix publication and exact suffix retry.
// Otherwise retain the body privately until libcurl confirms completion.
static void publish_range(struct priv *p, struct range_desc *range, int64_t now, bool finished)
{
    mp_mutex_lock(&p->mtx);
    int64_t old_reorder = stream_reorder(p);
    p->queued_bytes += range->received - range->retained;
    range->retained = range->received;
    if (p->validator || finished)
        range->published = range->received;
    range->complete = range->received == range->end - range->start && (p->validator || finished);
    if (range->complete)
        p->served_ranges++;
    if (range->complete && p->lane_probed && !p->probe_held) {
        int serving = 0;
        for (int n = 0; n < p->num_requests; n++)
            serving += p->requests[n].range && p->requests[n].ref.first_byte_ns;
        p->probe_held = serving >= p->lane_limit;
    }
    uint64_t ordered = advance_ordered(p);
    if (ordered && p->control_started_ns && p->control_phase &&
        p->ordered_pos > p->control_start && p->controller.trial_demand > 0)
    {
        // Immediately before this publication only the preceding prefix
        // could feed playback. A late leading range can release a whole
        // queue at once and look fast in the final average.
        uint64_t before = MPMAX(p->ordered_pos - ordered, p->control_start);
        double media = (before - p->control_start) / p->controller.trial_demand;
        double elapsed = MP_TIME_NS_TO_S(now - p->control_started_ns);
        p->control_lag = MPMAX(p->control_lag, elapsed - media);
    }
    p->ctx->ordered_bytes += ordered;
    p->total_ordered += ordered;
    p->ctx->reorder_bytes += (int64_t)stream_reorder(p) - old_reorder;
    p->ctx->peak_reorder_bytes = MPMAX(p->ctx->peak_reorder_bytes, p->ctx->reorder_bytes);
    update_gap(p, now);
    if (ordered && p->queue_open && p->consumer_waiting)
        mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);
}

static size_t dynamic_write_callback(char *ptr, size_t size, size_t nmemb,
                                     void *userdata)
{
    struct dynamic_request *request = userdata;
    struct priv *p = request->ref.p;
    struct range_desc *range = request->range;
    size_t bytes = size * nmemb;
    p->ctx->body_callbacks++;

    // Another connection brought the piece. fill_dynamic decides whether
    // this one reads its reply to the end.
    if (!range && request->response_ok && bytes <= request->length - request->fetch_pos) {
        request->fetch_pos += bytes;
        record_flight(&request->ref, mp_time_ns(), bytes);
        return bytes;
    }
    if (!range || !request->response_ok || p->stream_error ||
        atomic_load_explicit(&p->aborted, memory_order_relaxed)
        || bytes > request->length - request->fetch_pos) {
        return CURL_WRITEFUNC_ERROR;
    }
    int64_t now = record_received_bytes(&request->ref, bytes);
    p->target_reused = true;

    // The primary still feeds the ring. Stage its missing suffix only in
    // the free part, beyond the advancing tail, until the reply is whole.
    if (range == &p->primary_suffix) {
        uint64_t start = range->start + request->fetch_pos;
        uint64_t next = p->request_start + p->request_received;
        if (start + bytes > next) {
            size_t skip = start < next ? next - start : 0;
            size_t at = (p->tail + (start + skip - next)) % p->buffer_size;
            ring_store(p, at, ptr + skip, bytes - skip);
        }
        request->fetch_pos += bytes;
        return bytes;
    }

    // A retry without a strong validator re-reads the unpublished prefix.
    // A racing suffix may also overlap. Both must reproduce the same bytes.
    size_t pos = request->fetch_pos;
    size_t overlap = pos < range->received
        ? MPMIN(bytes, range->received - pos) : 0;
    if (!mp_curl_range_write(&range->data, pos, ptr, bytes, overlap)) {
        // A peer can finish and disarm this handle before the worker
        // drains curl's completion messages. Record the error now.
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return CURL_WRITEFUNC_ERROR;
    }
    p->ctx->copy_in_bytes += bytes - overlap;
    range->protocol_index = protocol_index(request->ref.http_version);
    request->fetch_pos = pos + bytes;
    if (request->fetch_pos > range->received) {
        retry_succeeded(p, &range->retry_pending);
        range->retry_count = 0; // only a range that gets no further gives up
        range->received = request->fetch_pos;
        if (range->challenger && (!p->validator || range->received == request->length)) {
            // With no validator the first body owns the whole range.
            // Never take a suffix from its peer. With a validator both
            // may contribute until publication recycles the descriptor.
            // Detach the loser outside the libcurl callback.
            struct dynamic_request *loser = request == range->request
                ? range->challenger : range->request;
            if (request == range->challenger)
                p->ctx->rescues_won++;
            else
                p->ctx->rescues_lost++;
            loser->range = NULL;
            range->request = request;
            range->challenger = NULL;
        }
        publish_range(p, range, now, false);
    }
    return bytes;
}

static const char *header_value(CURL *c, const char *name)
{
    struct curl_header *h = NULL;
    if (curl_easy_header(c, name, 0, CURLH_HEADER, -1, &h) == CURLHE_OK)
        return h->value;
    return NULL;
}

// RFC 9110 sections 8.8.2.2 and 13.1.5. A date is eligible only
// without an entity tag, even a weak one. Allow a minute for skew
// between the file and server clocks. Use the original HTTP date.
static const char *range_validator(CURL *curl, bool *is_date)
{
    *is_date = false;
    const char *etag = header_value(curl, "ETag");
    if (etag) {
        size_t len = strlen(etag);
        return len >= 2 && etag[0] == '"' && etag[len - 1] == '"' ? etag : NULL;
    }
    const char *modified = header_value(curl, "Last-Modified");
    const char *date = header_value(curl, "Date");
    if (!modified || !date || strlen(modified) != 29 || strlen(date) != 29 ||
        strcmp(modified + 25, " GMT") || strcmp(date + 25, " GMT"))
        return NULL;
    time_t file_time = curl_getdate(modified, NULL);
    time_t sent = curl_getdate(date, NULL);
    if (file_time == (time_t)-1 || sent == (time_t)-1 || difftime(sent, file_time) < 60)
        return NULL;
    *is_date = true;
    return modified;
}

static bool same_validator(const struct priv *p, CURL *curl)
{
    if (!p->validator)
        return true;
    const char *value = header_value(curl, p->validator_is_date ? "Last-Modified" : "ETag");
    return value && !strcmp(value, p->validator);
}

// Byte offsets address the stored representation only when nothing encoded
// it in transit. libcurl decodes what it is offered.
static bool identity_encoding(CURL *c)
{
    const char *ce = header_value(c, "Content-Encoding");
    return !ce || !ce[0] || strcasecmp(ce, "identity") == 0;
}

// curl would forward custom headers to every redirect. Stop at an origin
// change and return the new target, an empty string for a forbidden URL
// (including userinfo), or NULL to let curl continue.
static char *cross_origin_location(struct priv *p, CURL *c, struct bstr line)
{
    if (!bstr_case_startswith(line, bstr0("Location:")))
        return NULL;
    long resp = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &resp);
    if (resp < 300 || resp >= 400 || resp == 304)
        return NULL;
    char *current = NULL;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &current);
    char *location = bstrto0(NULL, bstr_strip(bstr_cut(line, 9)));
    CURLU *u = curl_url();
    char *resolved = NULL;
    // Check every Location, including those curl follows automatically.
    // Strip credentials only from the base used for validation so a relative
    // Location cannot inherit userinfo and be mistaken for one supplying it.
    if (u && current && location && !curl_url_set(u, CURLUPART_URL, current, 0) &&
        !curl_url_set(u, CURLUPART_USER, NULL, 0) &&
        !curl_url_set(u, CURLUPART_PASSWORD, NULL, 0) &&
        !curl_url_set(u, CURLUPART_URL, location, CURLU_DISALLOW_USER))
        curl_url_get(u, CURLUPART_URL, &resolved, 0);
    curl_url_cleanup(u);
    talloc_free(location);
    // Resolve a plain link once, through the same target change used for
    // stripped requests. Leave cookies and URL credentials to curl.
    const struct mp_network_opts *net = p->net_opts;
    bool sensitive = (net->referrer && net->referrer[0]) ||
                     (net->http_header_fields && net->http_header_fields[0]) ||
                     (net->tls_cert_file && net->tls_cert_file[0]);
    char origin[512];
    bool known = resolved && canonical_origin(resolved, origin, sizeof(origin));
    char *target = NULL;
    // After the first origin change, the active request already has
    // only playback headers. Still resolve the final origin while opening.
    bool stripped = p->redirects && p->probed && !p->refreshing;
    const char *authority = strstr(p->s->url, "://");
    const char *end = authority ? strpbrk(authority + 3, "/?#@") : NULL;
    bool plain = !sensitive && !net->cookies_enabled && (!end || *end != '@') &&
                 !p->single_use && c == p->curl && (!p->probed || p->refreshing);
    if (!known || plain || (sensitive && !stripped && strcmp(origin, p->origin) != 0)) {
        target = talloc_strdup(NULL, known ? resolved : "");
        if (plain)
            p->plain_target = true;
    }
    curl_free(resolved);
    return target;
}

// Only the original address receives credentials. Ranges and retries use
// the same target and stripped headers as the primary request.
// Takes ownership of target if it succeeds.
static bool set_request_target(struct priv *p, char *target, bool original)
{
    char origin[512];
    if (!target || !target[0] || !canonical_origin(target, origin, sizeof(origin))) {
        MP_ERR(p, "Redirect requires an HTTP(S) URL without userinfo\n");
        return false;
    }
    if (original) {
        p->redirects = 0;
        p->plain_target = p->target_reused = false;
    } else if (++p->redirects > p->opts->max_redirects) {
        MP_ERR(p, "Too many redirects\n");
        return false;
    }
    struct curl_slist *headers = build_header_list(p, original);
    talloc_free(p->url);
    p->url = target;
    if (p->net_opts->cookies_enabled)
        curl_easy_setopt(p->curl, CURLOPT_COOKIELIST, "ALL");
    apply_request_origin(p, p->curl, headers);
    curl_slist_free_all(p->headers);
    p->headers = headers;
    snprintf(p->origin, sizeof(p->origin), "%s", origin);
    p->http_limit = 0;
    return true;
}

static void refuse_range_redirect(struct priv *p, char *target)
{
    if (!target[0])
        MP_WARN(p, "Redirect requires an HTTP(S) URL without userinfo\n");
    else
        MP_WARN(p, "Redirect to another origin refused: the range carries "
                   "origin-specific headers\n");
    talloc_free(target);
}

static bool server_busy(long status)
{
    return status == 429 || (status >= 500 && status < 600);
}

static bool expired_link(long status)
{
    return status == 401 || status == 403 || status == 404 || status == 410;
}

static size_t dynamic_header_callback(char *buffer, size_t size, size_t nitems,
                                      void *userdata)
{
    struct dynamic_request *request = userdata;
    struct priv *p = request->ref.p;
    size_t bytes = size * nitems;
    struct bstr line = bstr_strip_linebreaks((bstr){buffer, bytes});
    char *redirect = cross_origin_location(p, request->curl, line);
    if (redirect) {
        refuse_range_redirect(p, redirect);
        return 0;
    }
    if (line.len > 0)
        return bytes;

    long resp = 0;
    curl_easy_getinfo(request->curl, CURLINFO_RESPONSE_CODE, &resp);
    if (resp < 200 || (resp >= 300 && resp < 400))
        return bytes;

    struct range_desc *range = request->range;
    if (!range)
        return bytes;
    if (server_busy(resp) || expired_link(resp))
        return 0; // do not wait for an error body
    uint64_t first = range->start + request->fetch_pos;
    uint64_t start = 0;
    uint64_t end = 0;
    int64_t total = -1;
    // Every range belongs to the primary's representation. Once a strong
    // validator is known, its omission is not permission to splice bytes.
    const char *alt_svc = header_value(request->curl, "Alt-Svc");
    if (alt_svc && parse_same_authority_h3(alt_svc, p->origin)) {
        p->h3_advertised = true;
        origin_record_h3_alt_svc(p->origin, true);
    }
    bool parsed = resp == 206 &&
        parse_exact_content_range(header_value(request->curl, "Content-Range"),
                                  &start, &end, &total);
    // Error documents may have unrelated validators. A different
    // representation of the file itself must stop both racing replies
    // even if the other handle finishes first.
    if (((resp == 200 || resp == 206) && !same_validator(p, request->curl)) ||
        (resp == 200 && !p->validator && request->fetch_pos) ||
        (parsed && total != p->content_size))
    {
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return 0;
    }
    // The same file, but all of it: some servers serve ranges only to one
    // request at a time. Nothing of it is used. See retry_transfer().
    if (resp == 200 && p->validator)
        return 0;
    bool valid = parsed && start == first && end == range->end &&
                 identity_encoding(request->curl);
    if (!valid) {
        MP_WARN(p, "parallel range %" PRIu64 "-%" PRIu64
                   " rejected (HTTP %ld)\n", first, range->end - 1, resp);
    }
    request->response_ok = valid;
    return bytes;
}

// Playback evidence has a real protocol and range size. Before the first
// response neither the destination nor the negotiated profile is known. Look
// again when automatic leaves HTTP/2, as that starts a new controller.
static void restore_samples(struct priv *p, int version)
{
    const struct mp_curl_control *policy = &p->ctx->configured;
    bool *checked = &p->checked_history[version != 11];
    if (*checked || !policy->num_samples || !matches_primary_origin(p) || version == 30)
        return;
    // A seek must not resurrect a hint contradicted by this playback.
    *checked = true;
    p->controller.preferred = 0;
    p->controller.active_profile = (struct mp_curl_profile){
        .http_version = version, .http_mode = p->http_mode,
        .connections = 1, .range_bytes = p->segment_size,
    };
    int64_t wall_ms = (int64_t)time(NULL) * 1000;
    int64_t newest = 0;
    double demand = p->ctx->media_bitrate;
    for (int n = 0; n < policy->num_samples; n++) {
        const struct mp_curl_sample *sample = &policy->samples[n];
        if (sample->requests < 1 || sample->requests > MPMIN(policy->max_requests, 16)
            || sample->updated_ms > wall_ms + 5000 || wall_ms - sample->updated_ms > INT64_C(604800000)
            // A count of streams on one connection must not open as many
            // connections. The reverse is a harmless first guess, but only
            // the winning count: other rates are no evidence here.
            || (sample->http_version && sample->http_version != version &&
                (version == 11 || sample->source != 2))
            || sample->range_bytes > p->opts->max_request_size)
            continue;
        if (sample->source == 2) {
            if (!sample->winner || sample->updated_ms <= newest || demand <= 0 ||
                demand < sample->demand_bps * .67 || demand > sample->demand_bps * 1.5 ||
                sample->ordered_bps < demand / 8 || p->opts->fixed_requests)
                continue;
            uint64_t budget = p->ctx->budget.baseline + p->ctx->budget.desired_extra;
            if (sample->range_bytes > budget / (2 * sample->requests))
                continue;
            newest = sample->updated_ms;
            if (p->controller.preferred)
                p->controller.counts[p->controller.preferred - 1] = (struct mp_curl_count_evidence){0};
            p->controller.preferred = sample->requests;
            p->controller.preferred_demand = sample->demand_bps;
            p->controller.active_profile.range_bytes = p->segment_size = sample->range_bytes;
            p->segment_lanes = sample->requests;
        }
        struct mp_curl_count_evidence *e = &p->controller.counts[sample->requests - 1];
        if (e->profile.http_version && e->profile.http_version != version)
            *e = (struct mp_curl_count_evidence){0};
        if (e->source > sample->source || (e->source == sample->source && e->updated_ms >= sample->updated_ms))
            continue;
        e->capacity = sample->ordered_bps;
        e->samples = 1;
        // A prior is a single initial guess. Only an actual completed
        // observation can increase playback_samples or refresh the store.
        e->sampled_ns = mp_time_ns();
        e->demand_bps = sample->demand_bps;
        e->updated_ms = sample->updated_ms;
        e->source = sample->source;
        e->profile = p->controller.active_profile;
        e->profile.requests = sample->requests;
        e->profile.connections = version == 11 ? sample->requests : 1;
        e->profile.http_version = sample->http_version ? version : 0;
        e->profile.range_bytes = sample->range_bytes;
        // What this server just did counts more than another evening,
        // perhaps on another network. Its first answer may still be running.
        if (p->ttfb_ms <= 0) {
            int64_t wait = p->primary_response_ns - p->primary_ref.started_ns;
            p->ttfb_ms = p->primary_response_ns && wait > 0 ? MP_TIME_NS_TO_S(wait) * 1000 : sample->ttfb_ms;
        }
    }
}

static void finalize_probe(struct priv *p)
{
    char *ctype = NULL;
    const char *effective = NULL;
    curl_easy_getinfo(p->curl, CURLINFO_CONTENT_TYPE, &ctype);
    curl_easy_getinfo(p->curl, CURLINFO_EFFECTIVE_URL, &effective);
    bstr mime = bstr_strip(bstr_split(bstr0(ctype), ";", NULL));
    talloc_free(p->probe_mime_type);
    talloc_free(p->probe_effective_url);
    p->probe_mime_type = mime.len ? bstrto0(NULL, mime) : NULL;
    p->probe_effective_url = talloc_strdup(NULL, effective);

    if (mp_msg_test(p->log, MSGL_DEBUG)) {
        long resp = 0;
        curl_easy_getinfo(p->curl, CURLINFO_RESPONSE_CODE, &resp);
        MP_DBG(p, "proto=%.*s ok=%d code=%ld size=%" PRId64 " seekable=%d type=%s\n",
               BSTR_P(*p->scheme), p->stream_ok, resp,
               p->content_size, p->seekable, ctype ? ctype : "-");
    }

    // Opening uses wall time. Reads use the pause-adjusted playback clock.
    if (!p->nested)
        p->retry.deadline_ns = 0;
    mp_mutex_lock(&p->mtx);
    p->probed = true;
    mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);
}

// Empty line is the end of the header. Skip intermediate 1xx and 3xx responses,
// we care about the final one.
static void probe_http(struct priv *p, struct bstr line)
{
    bool schedule_dynamic = false;
    if (line.len > 0) {
        // A new status line resets per-response state so that intermediate
        // 1xx/3xx responses don't leak ICY metadata into the final one.
        mp_mutex_lock(&p->mtx);
        if (bstr_startswith0(line, "HTTP/")) {
            mp_icy_reset(p->icy);
        } else {
            mp_icy_add_header(p->icy, line);
        }
        mp_mutex_unlock(&p->mtx);
        return;
    }

    long resp = 0;
    curl_easy_getinfo(p->curl, CURLINFO_RESPONSE_CODE, &resp);
    if (resp < 200 || (resp >= 300 && resp < 400))
        return;

    // The first range of an empty file is not satisfiable. Its body is
    // dropped and on_done() ends the stream.
    if (resp == 416 && p->request_start == 0 &&
        parse_content_range_total(header_value(p->curl, "Content-Range")) <= 0)
    {
        p->seekable = true;
        p->content_size = 0;
        p->reply_eof = true;
        p->stream_ok = true;
        goto done;
    }

    if (!is_http_success(resp)) {
        MP_ERR(p, "HTTP error %ld\n", resp);
        goto done;
    }
    p->reply_ranged = resp == 206;

    // A request with an explicit start offset must be honored by the server,
    // and any partial reply must start where it was asked to: its bytes go to
    // the reader at the requested offset.
    uint64_t response_start = 0, response_end = 0;
    bool range_ok = resp == 206 &&
        parse_content_range(header_value(p->curl, "Content-Range"),
                            &response_start, &response_end, &(int64_t){0}) &&
        response_start == (uint64_t)p->start_offset;
    if ((resp == 206 || p->start_offset > 0) && !range_ok) {
        MP_ERR(p, "Server ignored range request at offset %" PRId64 "\n",
               p->start_offset);
        goto done;
    }

    // Compressed responses are byte-addressed in the encoded representation,
    // which our caller can't translate, so they are non-seekable.
    bool compressed = !identity_encoding(p->curl);
    const char *ar = header_value(p->curl, "Accept-Ranges");
    bool accept_ranges = ar && strcasecmp(ar, "bytes") == 0;

    // Some servers reply 200 to an open-ended "Range: 0-" but 206 to explicit
    // byte ranges, so trust either. ICY metadata is interleaved with the body,
    // so byte ranges from the server don't line up with consumer offsets.
    p->seekable = !compressed && !mp_icy_active(p->icy) &&
                  (resp == 206 || accept_ranges);

    // Nothing can be requested after such a range. Unless it is all the
    // caller wants, drop it and ask for the file in one piece.
    if (resp == 206 && !p->seekable && response_end != p->request_end) {
        if (p->whole_file || p->start_offset || p->request_end) {
            MP_ERR(p, "Server sent only a part of an encoded stream\n");
            goto done;
        }
        p->whole_file = true;
        return;
    }

    uint64_t range_start = 0;
    uint64_t range_end = 0;
    int64_t total = -1;
    bool exact_range =
        resp == 206 &&
        parse_exact_content_range(header_value(p->curl, "Content-Range"),
                            &range_start, &range_end, &total);
    if (p->seekable) {
        if (exact_range) {
            p->content_size = total;
            p->primary_end = range_end;
        } else {
            // On any non-206 success code use Content-Length.
            if (resp != 206) {
                curl_off_t cl = -1;
                if (curl_easy_getinfo(p->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T,
                                      &cl) == CURLE_OK && cl >= 0)
                    total = cl;
            } else {
                total = parse_content_range_total(
                    header_value(p->curl, "Content-Range"));
            }
            p->content_size = total;
            // A full reply goes on past the range that was asked for.
            if (resp != 206)
                p->primary_end = MPMAX(total, 0);
        }
    }

    const char *cd = header_value(p->curl, "Content-Disposition");
    if (cd) {
        talloc_free(p->server_filename);
        p->server_filename = mp_parse_content_disposition(NULL, p->s, bstr0(cd));
    }
    const char *alt_svc = header_value(p->curl, "Alt-Svc");
    if (alt_svc) {
        bool has_h3 = parse_same_authority_h3(alt_svc, p->origin);
        if (has_h3 || strcasecmp(alt_svc, "clear") == 0) {
            p->h3_advertised = has_h3;
            origin_record_h3_alt_svc(p->origin, has_h3);
        }
    } else if (origin_h3_state(p->origin, NULL)) {
        p->h3_advertised = true;
    }
    const char *validator = range_validator(p->curl, &p->validator_is_date);
    talloc_free(p->validator);
    p->validator = validator ? talloc_strdup(NULL, validator) : NULL;

    p->stream_ok = true;
    p->response_ok = true;
    schedule_dynamic = p->seekable && exact_range &&
                       range_start == p->request_start &&
                       p->opts->max_request_size > 0;
    p->dynamic_supported = schedule_dynamic;
    if (schedule_dynamic) {
        p->primary_response_ns = mp_time_ns();
        refresh_handle(&p->primary_ref);
        mp_mutex_lock(&p->mtx);
        p->distant = p->main_playback && shortest_rtt_ms(p) >= 100;
        mp_mutex_unlock(&p->mtx);
        if (p->main_playback)
            restore_samples(p, p->primary_ref.http_version);
    }
done:
    finalize_probe(p);
    if (p->stream_ok && schedule_dynamic)
        p->deferred = start_dynamic;
}

static void validate_http_response(struct priv *p, struct bstr line)
{
    if (line.len > 0)
        return;

    long resp = 0;
    curl_easy_getinfo(p->curl, CURLINFO_RESPONSE_CODE, &resp);
    if (resp < 200 || (resp >= 300 && resp < 400))
        return;

    uint64_t start = 0;
    uint64_t end = 0;
    int64_t total = -1;
    const char *range = header_value(p->curl, "Content-Range");

    // A 416 past the end of a file of unknown size is its end, and states
    // the size if the server knows it by now. One that states a size past
    // the requested offset contradicts itself and is an error.
    if (resp == 416 && p->content_size < 0) {
        total = parse_content_range_total(range);
        if (total < 0 || total <= (int64_t)p->request_start) {
            if (total >= 0) {
                mp_mutex_lock(&p->mtx);
                p->content_size = total;
                mp_mutex_unlock(&p->mtx);
            }
            p->reply_eof = true;
            p->response_ok = false;
            return;
        }
    }

    // Servers may cap a reply short of the requested range; on_done()
    // continues from where it stopped.
    p->reply_ranged = resp == 206;
    // Continuations must retain the primary's strong validator. Its omission
    // cannot authorize appending an unverified representation either.
    bool valid =
        same_validator(p, p->curl) && is_http_success(resp) &&
        (!p->seekable ||
         (resp == 206 && identity_encoding(p->curl) &&
          parse_content_range(range, &start, &end, &total) &&
          start == p->request_start &&
          (!p->primary_end || end <= p->primary_end) &&
          (total == p->content_size || p->content_size < 0)));
    if (!valid) {
        MP_WARN(p, "range %" PRIu64 "-%" PRIu64
                   " rejected (HTTP %ld)\n",
                p->request_start, p->primary_end - 1, resp);
    }
    p->cancelled_peer = false;
    p->response_ok = valid;
    if (valid && !p->refreshing)
        p->target_reused = true;
    if (valid && resp == 206 && p->dynamic_supported && !p->dynamic_started) {
        // A seek request can be capped below its requested end. Schedule
        // later ranges only after learning the actual primary reply end;
        // using the planned end here would leave a permanent byte gap.
        p->primary_end = end;
        p->primary_response_ns = mp_time_ns();
        refresh_handle(&p->primary_ref);
        p->deferred = start_dynamic;
    }
}

// Called per header line.
static size_t header_callback(char *buffer, size_t size, size_t nitems, void *userdata)
{
    struct priv *p = userdata;
    size_t bytes = size * nitems;
    struct bstr line = bstr_strip_linebreaks((bstr){buffer, bytes});

    char *redirect = cross_origin_location(p, p->curl, line);
    if (redirect) {
        // The opening request follows it without the fields; a later one
        // to the same file is refused rather than leak them.
        if (!p->probed || p->refreshing)
            p->redirect = redirect;
        else
            refuse_range_redirect(p, redirect);
        return 0;
    }

    if (!line.len) {
        long status = 0;
        curl_easy_getinfo(p->curl, CURLINFO_RESPONSE_CODE, &status);
        if (server_busy(status) || expired_link(status))
            return 0; // keep the opener waiting for a successful probe
    }
    if (p->probed)
        validate_http_response(p, line);
    else
        probe_http(p, line);
    if (!p->probed && p->whole_file && p->reply_ranged)
        return 0; // on_done() starts again
    return bytes;
}

// Headers whose values carry no credentials or request targets. Everything
// else is logged by name only: providers authenticate with headers of their
// own naming, and URLs carry tokens in their queries.
static bool header_value_loggable(bstr name)
{
    static const char *const names[] = {
        "accept", "accept-encoding", "accept-ranges", "age", "alt-svc",
        "cache-control", "connection", "content-encoding", "content-length",
        "content-range", "content-type", "date", "etag", "keep-alive",
        "last-modified", "range", "retry-after", "server", "transfer-encoding",
        "vary",
    };
    for (int n = 0; n < MP_ARRAY_SIZE(names); n++) {
        if (bstrcasecmp0(name, names[n]) == 0)
            return true;
    }
    return false;
}

static void trace_header_line(struct priv *p, const char *prefix, bstr line,
                              bool request_line)
{
    if (!line.len)
        return;
    if (request_line) {
        // "GET /path?query HTTP/1.1": keep the method and the version.
        bstr method = bstr_split(line, " ", &line);
        int version = bstrrchr(line, ' ');
        bstr proto = version >= 0 ? bstr_cut(line, version + 1) : (bstr){0};
        MP_TRACE(p, "%s%.*s <target> %.*s\n", prefix, BSTR_P(method), BSTR_P(proto));
        return;
    }
    int colon = bstrchr(line, ':');
    if (colon < 0) {
        // A status line, which carries only the protocol and the code.
        MP_TRACE(p, "%s%.*s\n", prefix, BSTR_P(line));
        return;
    }
    bstr name = bstr_splice(line, 0, colon);
    if (header_value_loggable(name)) {
        MP_TRACE(p, "%s%.*s\n", prefix, BSTR_P(line));
    } else {
        MP_TRACE(p, "%s%.*s: <redacted>\n", prefix, BSTR_P(name));
    }
}

static int debug_callback(CURL *handle, curl_infotype type, char *data, size_t size,
                          void *userdata)
{
    struct priv *p = userdata;
    if (!mp_msg_test(p->log, MSGL_TRACE))
        return 0;
    bstr msg = (bstr){data, size};
    switch (type) {
    case CURLINFO_TEXT: {
        // libcurl's own notes quote redirect targets in full.
        bstr text = bstr_strip_linebreaks(msg);
        int url = bstr_find0(text, "://");
        if (url >= 0) {
            while (url > 0 && text.start[url - 1] != ' ' && text.start[url - 1] != '\'')
                url--;
            MP_TRACE(p, "* %.*s<url>\n", url, text.start);
        } else {
            MP_TRACE(p, "* %.*s\n", BSTR_P(text));
        }
        break;
    }
    case CURLINFO_HEADER_IN:
        trace_header_line(p, "< ", bstr_strip_linebreaks(msg), false);
        break;
    case CURLINFO_HEADER_OUT: {
        // libcurl hands over the whole request header block at once.
        bool first = true;
        while (msg.len) {
            bstr line = bstr_strip_linebreaks(bstr_getline(msg, &msg));
            trace_header_line(p, "> ", line, first);
            first = false;
        }
        break;
    }
    default:
        break;
    }
    return 0;
}

// Request handling

static bool is_recoverable_error(CURLcode code)
{
    switch (code) {
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
    case CURLE_PARTIAL_FILE:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_GOT_NOTHING:
    case CURLE_COULDNT_CONNECT:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
    case CURLE_HTTP3:
    case CURLE_QUIC_CONNECT_ERROR:
        return true;
    default:
        return false;
    }
}

// The request could not be started. This also ends the probe in curl_open().
static void request_failed(struct priv *p, int error)
{
    mp_mutex_lock(&p->mtx);
    p->probed = true;
    p->stream_error = error;
    mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);
}

static void cancel_primary_suffix(struct priv *p)
{
    if (p->primary_suffix.request) {
        struct dynamic_request *other = p->primary_suffix.request;
        other->range = NULL;
        p->primary_suffix.request = NULL;
        cut_transfer(&other->ref);
        p->ctx->rescues_lost++;
    }
}

// The first reply broke off while its copy had the rest on the way.
static bool copy_goes_on(const struct priv *p)
{
    return p->primary_suffix.request && !p->primary_ref.pool;
}

static void start_request(struct priv *p)
{
    cancel_primary_suffix(p);
    p->held_primary_ns = 0;
    if (atomic_load_explicit(&p->ctx->failed, memory_order_relaxed)) {
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }

    uint64_t start = p->request_start;

    bool ranged = p->probed ? p->seekable : !p->whole_file;
    bool chunked = ranged && p->opts->max_request_size > 0 && !p->long_request;
    bool capped = ranged && p->request_end > 0;

    bool past_size = p->seekable && p->content_size >= 0 && start >= p->content_size;
    bool past_end = capped && start >= p->request_end;
    if (past_size || past_end) {
        mp_mutex_lock(&p->mtx);
        p->stream_eof = true;
        mp_cond_broadcast(&p->cond);
        mp_mutex_unlock(&p->mtx);
        return;
    }

    char range[64];
    if (chunked || capped) {
        uint64_t end = UINT64_MAX;
        if (chunked) {
            uint64_t bytes = p->opts->max_request_size;
            if (!p->probed || p->seek_probe || (p->dynamic_supported && !p->dynamic_started)) {
                bytes = MPMIN(bytes, 256 << 10);
                p->seek_probe = false;
            }
            end = bytes - 1 > UINT64_MAX - start
                ? UINT64_MAX : start + bytes - 1;
        }
        if (p->content_size > 0)
            end = MPMIN(end, p->content_size - 1);
        if (capped)
            end = MPMIN(end, p->request_end - 1);
        // The queue begins there, however long this request becomes.
        if (p->dynamic_started && p->primary_end > start)
            end = p->primary_end - 1;
        snprintf(range, sizeof(range), "%" PRIu64 "-%" PRIu64, start, end);
        curl_easy_setopt(p->curl, CURLOPT_RANGE, range);
        p->primary_end = end == UINT64_MAX ? 0 : end + 1;
    } else if (ranged) {
        snprintf(range, sizeof(range), "%" PRIu64 "-", start);
        curl_easy_setopt(p->curl, CURLOPT_RANGE, range);
        p->primary_end = 0;
    } else {
        curl_easy_setopt(p->curl, CURLOPT_RANGE, NULL);
        p->primary_end = 0;
    }
    if (p->deferred == start_dynamic)
        p->deferred = NULL;
    p->primary_done = false;
    p->primary_response_ns = 0;
    p->response_ok = false;
    p->reply_ranged = false;
    p->reply_eof = false;

    p->request_received = 0;
    p->paused_bytes = 0;
    CURLMcode result = start_transfer(&p->primary_ref);
    if (result != CURLM_OK) {
        MP_ERR(p, "could not start curl request: %s\n",
               curl_multi_strerror(result));
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }
}

static uint64_t dynamic_limit(const struct priv *p)
{
    uint64_t limit = p->content_size;
    if (p->request_end > 0)
        limit = MPMIN(limit, p->request_end);
    return limit;
}

static void reset_phase(struct priv *p, int64_t now)
{
    p->phase_completed = 0;
    p->phase_blocked = p->phase_raced = false;
    p->phase_active_ns = 0;
    p->learning_updated_ns = learning_time(p->ctx, now);
    p->phase_wall_ns = now;
    p->phase_poll_ns = p->ctx->poll_ns;
    p->phase_ring_ns = p->ctx->ring_wait.active_ns;
    p->phase_ordered_start = p->total_ordered;
    mp_mutex_lock(&p->mtx);
    p->phase_hol_ns = p->hol_ns;
    p->phase_consumer_start = p->delivered_bytes;
    mp_mutex_unlock(&p->mtx);
    p->phase_invalid = false;
    p->phase_http = 0;
}

// With mtx held. A grant above the independent baseline is a loan from
// the unused packet cache. This also bounds reservations for trial batches.
static uint64_t range_room(struct priv *p)
{
    uint64_t base = p->ctx->budget.baseline - p->ring_allocation;
    return mp_curl_range_room(MPMAX(base, p->cache_room), p->queue_allocation,
                              !p->range_count);
}

static struct mp_curl_observation stream_observation(struct priv *p, int64_t now)
{
    struct curl_ctx *ctx = p->ctx;
    double wall = MPMAX(1e-6, MP_TIME_NS_TO_S(now - p->phase_wall_ns));
    double active = MPMAX(1e-6, MP_TIME_NS_TO_S(p->phase_active_ns));
    struct mp_curl_observation o = {
        .now_ns = now, .wall_ms = (int64_t)time(NULL) * 1000,
        .epoch = p->epoch, .profile_generation = p->generation,
        .requests = p->selected_requests, .max_requests = p->lane_limit,
        .fixed_requests = p->opts->fixed_requests,
        .capacity = (p->total_ordered - p->phase_ordered_start) / active,
        .demand_bps = p->main_playback ? ctx->media_bitrate : 0,
        .buffer_seconds = ctx->buffer_seconds,
        .protect_playback = p->main_playback && ctx->state_updates,
        .buffer_valid = ctx->state_updates && isfinite(ctx->playback_state.buffer_seconds) && ctx->playback_state.buffer_seconds >= 0,
        .paused = ctx->playback_paused, .seeking = ctx->playback_seeking || p->seek_pending,
        .waiting_for_cache = ctx->state_updates && (!ctx->playback_state.restart_complete ||
            ctx->playback_state.paused_for_cache || ctx->buffer_seconds < ctx->playback_state.cache_wait_seconds),
        .retrying = p->retry.pending > 0,
        .underrun = ctx->playback_state.underrun, .eof = ctx->playback_state.eof,
        .foreign = ctx->background_network, .explore = p->main_playback && p->opts->explore,
        .worker_cpu = ctx->worker_cpu, .worker_cpu_available = ctx->worker_cpu_available,
        .network_wait_available = p->phase_wall_ns && now > p->phase_wall_ns,
        .network_wait_ratio = MP_TIME_NS_TO_S(ctx->poll_ns - p->phase_poll_ns) / wall,
        .storage_ratio = MP_TIME_NS_TO_S(ctx->ring_wait.active_ns - p->phase_ring_ns) / wall,
        .blocked = p->phase_blocked || p->phase_invalid || p->phase_raced,
        .raced = p->heavy_path && p->phase_raced && !p->phase_blocked && !p->phase_invalid,
        .ordered_bytes = p->total_ordered, .next_offset = p->next_schedule,
        .playable_progress = ctx->buffer_seconds > 0,
        .rtt_ms = -1, .ttfb_ms = p->ttfb_ms, .slow_origin = p->slow_origin,
        .resources_valid = !p->transitioning && !p->pool_transition &&
            (!ctx->experiment_stream || ctx->experiment_stream == p->stream_id),
        .free_raw_bytes = mp_curl_budget_raw_available(&ctx->budget),
        .range_limit = p->opts->max_request_size,
        .batch_cap = ctx->budget.baseline <= (4 << 20) ? 8 << 20 : 32 << 20,
        .constrained = ctx->budget.baseline <= (4 << 20),
        .memory_pressure = mp_curl_budget_committed(&ctx->budget) > ctx->budget.desired_extra,
    };
    o.ordered_ratio = o.demand_bps > 0 ? o.capacity * 8 / o.demand_bps : 1;
    mp_mutex_lock(&p->mtx);
    o.hol_ratio = MP_TIME_NS_TO_S(p->hol_ns - p->phase_hol_ns) / wall;
    o.free_descriptors = p->num_ranges - p->range_count;
    o.consumer_progress = p->delivered_bytes > p->phase_consumer_start;
    o.queued_raw_bytes = p->queue_allocation;
    o.free_raw_bytes = MPMIN(o.free_raw_bytes, range_room(p));
    o.reader_starved = p->consumer_waiting && !p->learning_active && !stream_readable(p);
    o.consumer_wanted = p->consumer_waiting || (!ctx->playback_state.idle && !ctx->playback_state.eof);
    o.prefix_incomplete = p->range_count && !p->ranges[p->range_head].complete;
    o.reorder_growing = stream_reorder(p) > 0;
    // Bytes waiting in the ring are playback the reader has not reached yet:
    // with a small demuxer cache they are most of what is buffered.
    if (o.buffer_valid && o.demand_bps > 0)
        o.buffer_seconds += stream_readable(p) * 8.0 / o.demand_bps;
    if (p->hol_started_ns)
        o.hol_ratio += MP_TIME_NS_TO_S(now - p->hol_started_ns) / wall;
    mp_mutex_unlock(&p->mtx);
    o.cache_target_reached = ctx->playback_state.max_fw_bytes > 0 &&
        ctx->playback_state.fw_bytes >= ctx->playback_state.max_fw_bytes * .9;
    if (o.cache_target_reached || (o.buffer_valid && !o.seeking && o.buffer_seconds >= 10))
        p->building_reserve = false;
    o.building_reserve = p->building_reserve;
    int protocol = p->phase_http ? p->phase_http : p->evidence_http;
    if (!protocol)
        protocol = p->primary_ref.http_version;
    o.profile = (struct mp_curl_profile){
        .requests = p->selected_requests,
        .connections = protocol == 11 || p->split_h2 ? p->selected_requests : 1,
        .http_mode = p->http_mode, .http_version = protocol,
        .range_bytes = p->segment_size, .udp_receive_bytes = protocol == 30 ? p->udp_requested : 0,
    };
    // Use four complete 250 ms buckets after the first second. Count
    // only independent lanes that have all been carrying data. A server
    // serializing requests must not look like a per-connection cap.
    if (wall >= 1.25 && now - p->startup_ns >= MP_TIME_S_TO_NS(2.25) &&
        p->learning_active == p->selected_requests &&
        (o.profile.connections > 1 || (p->selected_requests == 1 && p->controller.line_rate > 0)) &&
        atomic_load_explicit(&ctx->active_streams, memory_order_relaxed) == 1)
    {
        double received = 0;
        int serving = 0;
        for (int n = 0; n < p->num_requests; n++) {
            if (!p->requests[n].ref.pool)
                continue;
            int64_t bytes = rate_current(&ctx->lanes[n], now);
            serving += bytes > 0;
            received += bytes;
        }
        if (serving == p->selected_requests)
            o.received_per_second = received;
    }
    inspect_tcp_sockets(p, &o.rtt_ms, NULL, NULL);
    o.rtt_ms = mp_curl_path_rtt_ms(o.rtt_ms, p->connect_rtt_ms, 0);
    if (p->control_phase) {
        o.phase_start = p->control_start;
        o.prefix_lag_seconds = p->control_lag;
        o.phase_bytes = p->ordered_pos > p->control_start
            ? MPMIN(p->ordered_pos, p->control_end) - p->control_start : 0;
        // Capacity over the time requests were actually transferring: a
        // phase that waits on a full ring measures the consumer otherwise.
        o.phase_seconds = p->control_started_ns
            ? MPMIN(MP_TIME_NS_TO_S(now - p->control_started_ns), MP_TIME_NS_TO_S(p->phase_active_ns)) : 0;
        o.phase_short = p->control_end > dynamic_limit(p);
    }
    return o;
}


static void inspect_tcp_sockets(const struct priv *p, double *out_rtt_ms,
                                uint64_t *out_rcv_wnd, int *out_tcp_conns)
{
    double rtt_ms = -1;
    uint64_t rcv_wnd = 0;
    int conns = 0;
#if HAVE_SOCKET_PROBES
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *socket = &p->ctx->sockets[n];
        if (socket->fd == CURL_SOCKET_BAD || !socket->tcp || elsewhere(p, socket))
            continue;
        conns++;
        if (socket->state.rtt_us >= 0)
            rtt_ms = MPMAX(rtt_ms, socket->state.rtt_us / 1000.0);
        int64_t window = socket->state.link.window;
#if defined(__linux__)
        // Keep the diagnostic reading unknown on older kernels. Only
        // the scheduling decision can use an estimate in its place.
        if (out_rcv_wnd && window < 0 && socket->connection_id) {
            for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next) {
                if (ref->p != p || ref->kind == CURL_HANDLE_WARM ||
                    ref->connection_id != socket->connection_id)
                    continue;
                window = mp_curl_linux_window(window, socket->state.link.rcvbuf,
                                              p->ctx->adv_win_scale, socket->state.link.window_cap,
                                              socket->body_bytes);
                break;
            }
        }
#endif
        if (window > 0)
            rcv_wnd = rcv_wnd ? MPMIN(rcv_wnd, (uint64_t)window) : (uint64_t)window;
    }
#endif
    if (out_rtt_ms)
        *out_rtt_ms = rtt_ms;
    if (out_rcv_wnd)
        *out_rcv_wnd = rcv_wnd;
    if (out_tcp_conns)
        *out_tcp_conns = conns;
}

// The window that limits a connection on this path, 0 while none has carried
// enough to tell. What a socket advertises at the moment shrinks with unread
// data, and a new one starts small.
static uint64_t path_window(const struct priv *p)
{
    int64_t largest = 0;
#if HAVE_SOCKET_PROBES
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *socket = &p->ctx->sockets[n];
        if (socket->fd == CURL_SOCKET_BAD || !socket->tcp || elsewhere(p, socket))
            continue;
        largest = mp_curl_path_window(largest, socket->max_window, socket->window_exercised);
    }
#endif
    return largest;
}

// A cold socket's read space is not its growth limit. These are initial
// payload estimates only. Never shrink a window the socket has demonstrated.
static uint64_t initial_window(const struct priv *p, uint64_t advertised)
{
    int64_t limit = p->ctx->host_autotune_max;
    uint64_t estimate = 0;
#if defined(__linux__)
    return mp_curl_linux_initial_window(limit, advertised, HAVE_STARFISH ? MP_CURL_WEBOS :
                                        HAVE_ANDROID ? MP_CURL_ANDROID : MP_CURL_LINUX);
#elif defined(__APPLE__)
    // XNU 12377.121.6 tcp_input.c (autorcvbufmax) and tcp_subr.c (tcp_init).
    // The 2 MiB base can grow on larger devices. A sandbox can hide sysctl.
    estimate = limit > 0 ? (uint64_t)limit : 2 << 20;
#else
    // Windows lets a window grow to 16 MiB, or to 1 MiB and less where a
    // policy restricts it, and does not say which. A new socket advertises
    // 64 KiB, which is no sign of a limit.
    (void)limit;
    estimate = 2 << 20;
#endif
    estimate = MPMAX(estimate, advertised);
    return estimate ? estimate : 256 << 10; // unknown, assumed cold allowance
}

// The shortest round trip seen on this path, or answer, which holds one. Our
// own ranges fill the queue of a slow link, and a lost handshake packet costs a
// second: any other reading takes these for distance.
static double shortest_rtt_ms(const struct priv *p)
{
    double rtt_ms = 0;
#if HAVE_SOCKET_PROBES
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *socket = &p->ctx->sockets[n];
        double delay_ms = socket->state.link.base_delay_us / 1000.0;
        if (socket->fd != CURL_SOCKET_BAD && !elsewhere(p, socket))
            rtt_ms = shorter(rtt_ms, delay_ms);
    }
#endif
    rtt_ms = rtt_ms > 0 ? rtt_ms : p->connect_rtt_ms;
    return rtt_ms > 0 ? shorter(rtt_ms, shorter(p->least_ttfb_ms, p->least_ttfb_before_ms)) : 0;
}

// A long path needs enough bytes for the pipe. Even a nearby server may
// make the viewer wait for every GET. Cover that wait at playback demand,
// so a high peak on a low bitrate file does not inflate the queue.
static void size_ranges(struct priv *p)
{
    p->refill_rate = 0;
    if (p->control_phase || p->transitioning || p->opts->max_request_size <= 0 || p->paused)
        return;
    int lanes = MPCLAMP(p->selected_requests, 1, MP_CURL_MAX_LANES);
    struct curl_ctx *ctx = p->ctx;
    const struct mp_curl_budget *b = &ctx->budget;
    uint64_t budget = b->baseline + b->desired_extra;
    double path_rtt_ms = shortest_rtt_ms(p);
    double demand = MPMAX(ctx->media_bitrate, demand_floor(ctx, mp_time_ns())) / 8.0;
    // A seek briefly has neither a socket nor a new reply. Keep the
    // previous loan until we know the path of the new connection.
    if (p->heavy_path && (p->seek_pending || ctx->playback_state.seeking) && path_rtt_ms <= 0)
        return;
    p->range_grant = 0;
    p->heavy_path = false;
    if (p->nearby) {
        p->segment_size = mp_curl_range_for_count(1 << 20, 0, lanes, budget, p->opts->max_request_size);
        p->segment_lanes = lanes;
        return;
    }
    if (p->main_playback && path_rtt_ms >= 100 && (film_version(p) == 11 || p->split_h2)) {
        const struct mp_curl_playback_state *state = &ctx->playback_state;
        if (state->max_fw_bytes > 0)
            p->cache_full = state->fw_bytes >= state->max_fw_bytes * (p->cache_full ? .5 : .9);
        uint64_t extra = b->desired_extra > b->sockets ? b->desired_extra - b->sockets : 0;
        struct mp_curl_range_plan plan = mp_curl_playback_range(
            demand, path_rtt_ms / 1000, lanes, p->opts->max_request_size, b->baseline / 2 + extra);
        p->heavy_path = plan.batch;
        bool moving = state->max_fw_bytes > 0 && p->played &&
                      state->restart_complete && !state->user_paused && !state->paused_for_cache &&
                      !state->seeking && !p->seek_pending && !p->retry.pending &&
                      state->buffer_seconds > 2 && film_version(p) == 11 && lanes > 1;
        if (plan.batch && (!p->cache_full || state->seeking || p->seek_pending || moving) &&
            (!state->eof || state->seeking || p->seek_pending) &&
            !ctx->background_network && !ctx->configured.app_hidden &&
            atomic_load_explicit(&ctx->active_streams, memory_order_relaxed) == 1)
        {
            // Ask before the first picture. The ring still owns its
            // prefix and sibling reserve. Only spend an actual grant.
            p->range_grant = 8 * plan.batch + b->sockets;
            p->segment_size = plan.piece;
            p->segment_lanes = lanes;
            if (moving) {
                // The demuxer does not yet count the pieces already on
                // their way. They can occupy all the remaining cache.
                mp_mutex_lock(&p->mtx);
                uint64_t room = range_room(p);
                mp_mutex_unlock(&p->mtx);
                double rate = ctx->media_bitrate > 0 ? ctx->media_bitrate / 8.0 : demand;
                p->refill_rate = mp_curl_refill_rate(rate, state->fw_bytes, state->max_fw_bytes,
                                                     room, p->cache_full);
            }
            if (p->refill_rate) {
                p->cache_full = true;
                p->segment_size = mp_curl_refill_piece(p->refill_rate, path_rtt_ms / 1000,
                                                       lanes, plan.piece);
            }
            return;
        }
        if (plan.batch)
            budget = b->baseline;
    }
    // The previous batch covered the path, not each individual lane.
    // Rebalance future ranges only. In-flight ranges keep their offsets.
    p->segment_size = mp_curl_range_for_count(p->segment_size, p->segment_lanes, lanes,
        budget, p->opts->max_request_size);
    // Startup can raise the count and end in the same step.
    p->segment_lanes = p->startup ? 0 : lanes;
    // Only the requests actually starting share the ring. A ceiling of
    // eight must not cut a single active lane down to 64 KiB.
    // A refused batch leaves the surviving connections with a larger
    // share too. Keep the holes intact and resize the following ranges.
    if ((p->next_schedule == p->primary_end && (lanes > 1 || p->primary_done)) ||
        (p->retry.pending && p->lane_limit < p->opts->parallel_requests))
        p->segment_size = MPMAX(p->segment_size, initial_range_size(p, lanes));
    // Once the decoder prefix is on its way, fill the reserve with
    // a full automatic batch even on a short path. A fixed count uses
    // the measured path below, independent of this startup policy.
    if (p->building_reserve && lanes > 1 && !p->controller.preferred &&
        !p->opts->fixed_requests &&
        (film_version(p) == 11 || p->split_h2) &&
        p->ordered_pos - p->primary_end >= p->segment_size && p->next_schedule >= p->restart_end)
    {
        uint64_t batch = MPMIN(1 << 20, p->ctx->budget.baseline / 4);
        uint64_t per_lane = mp_curl_range_share(batch, 1, lanes);
        p->segment_size = MPMAX(p->segment_size, MPMIN(p->opts->max_request_size, per_lane));
    }
    double ttfb_ms = shorter(p->least_ttfb_ms, p->least_ttfb_before_ms);
    ttfb_ms = ttfb_ms > 0 ? ttfb_ms : p->ttfb_ms;
    // Grow early during startup or from provisional capacity only on a
    // measured long path, or on a near origin whose response delay every
    // range pays. Otherwise high TTFB on a short path can reflect server
    // queueing/serialization rather than BDP.
    bool real_high_rtt = path_rtt_ms >= 100.0;
    bool provisional = real_high_rtt || p->slow_origin;
    // Larger ranges can hide request overhead, but cannot fix a slow body.
    // Leave small lanes free to compare counts on a serializing origin.
    // A validated continuation can feed the reader while it arrives.
    // With no more connections available, amortize the measured wait
    // over eight round trips of body data. Keep two batches within the
    // budget and never ask ahead for more than a second of demand here.
    if (film_version(p) == 11 && p->validator &&
        p->lane_limit < p->opts->parallel_requests && p->primary_done &&
        demand > 0 && p->body_rate > 0)
    {
        double wait = MPMAX(path_rtt_ms, ttfb_ms) / 1000;
        double bytes = MPMIN(demand / lanes, 8 * wait * p->body_rate);
        uint64_t upper = MPMIN((uint64_t)p->opts->max_request_size, budget / (2 * lanes));
        p->segment_size = MPMAX(p->segment_size, (size_t)MPCLAMP(bytes, 0, upper));
    }
    bool warm = (p->answers >= 2 || p->least_ttfb_before_ms > 0) &&
                demand > 0 && p->body_rate * lanes >= demand &&
                path_rtt_ms > 0 && path_rtt_ms < 35;
    if (p->startup && !provisional && !warm)
        return;
    // A full link holds back every answer, and by as much the kernel's round trip
    // is above its shortest. The rest is the way, and a server or proxy that has
    // to fetch the range.
    double queued_ms = 0;
    if (!provisional)
        inspect_tcp_sockets(p, &queued_ms, NULL, NULL);
    queued_ms = MPMAX(queued_ms - path_rtt_ms, 0);
    // Another stream on the same link can hold back even the first answer.
    double rtt = (real_high_rtt ? path_rtt_ms : MPCLAMP(ttfb_ms - queued_ms, 0.0, 300.0)) / 1000.0;
    double capacity = p->controller.counts[lanes - 1].capacity;
    if (provisional) {
        if (!(capacity > 0) && p->ctx->capacity > 0)
            capacity = (double)p->ctx->capacity;
        if (!(capacity > 0) && p->ctx->media_bitrate > 0)
            capacity = p->ctx->media_bitrate / 8.0 * 1.75;
    }
    if (rtt < .1 && warm)
        capacity = demand;
    if (!(capacity > 0) || (rtt < .1 && !warm))
        return;
    uint64_t denom_lanes = real_high_rtt || warm ? MPMAX(2, lanes) : (uint64_t)p->opts->parallel_requests;
    uint64_t upper = MPMIN(MPMIN((uint64_t)p->opts->max_request_size, 16ULL << 20),
                           budget / (2 * denom_lanes));
    uint64_t lower = MPMAX(p->segment_size, 1);
    if (upper <= lower)
        return;
    // Amortize a recurring wait over four such intervals per lane.
    uint64_t target = (uint64_t)MPCLAMP(capacity / lanes * rtt * (provisional ? 8.0 : 4.0), lower, upper);
    uint64_t size = lower;
    while (size * 2 <= target)
        size *= 2;
    if (size >= p->segment_size * 2) {
        MP_VERBOSE(p, "range size %zu -> %" PRIu64 " (rtt %.0f ms, ttfb %.0f ms)\n",
                   p->segment_size, size, path_rtt_ms, ttfb_ms);
        p->segment_size = size;
    }
}

// Wire curl_policy decisions for auto HTTP version selection (escaping the
// HTTP/2 single-socket multiplexing trap or promoting eligible HTTP/3).
// What was learned over HTTP/1.1 applies from the first batch on, both the
// count and what the origin taught about its connections.
static void begin_http1(struct priv *p, int64_t now)
{
    if (p->checked_history[0])
        return;
    restore_samples(p, 11);
    p->checked_history[0] = true;
    follow_origin_limit(p, now);
    // Startup asks for the count itself.
    int count = MPMIN(p->controller.preferred, MPMIN(p->lane_limit, 16));
    if (!p->startup && count > p->selected_requests) {
        p->selected_requests = count;
        p->phase_invalid = true;
    }
}

static void evaluate_auto_transport(struct priv *p, int64_t now,
                                    bool h2_prefix_shortfall)
{
    struct curl_ctx *ctx = p->ctx;
    if (p->http_mode == 0 && p->auto_prefer_h1 && !p->pool_transition && !p->transitioning)
        begin_http1(p, now);
    double tcp_rtt_ms = -1;
    int tcp_conns = 0;
    inspect_tcp_sockets(p, &tcp_rtt_ms, NULL, &tcp_conns);
    double effective_rtt_ms = mp_curl_path_rtt_ms(tcp_rtt_ms, p->connect_rtt_ms, p->ttfb_ms);
    bool tls = !strncmp(p->url, "https://", 8);

    // curl answers a refused UDP socket with one HTTP/2 connection. Without
    // HTTP/3 the choice below is open again. A new pool clears udp_limited.
    if (p->http_mode == 0 && p->auto_h3_active && p->udp_limited) {
        MP_INFO(p, "no receive buffer for automatic HTTP/3\n");
        p->auto_h3_active = false;
        p->auto_h3_refused = true;
        p->pool_transition = true;
        p->last_reason = MP_CURL_REASON_H3_BUFFER;
    }

    // 1. Guard active automatic HTTP/3 with mp_curl_h3_revert().
    if (p->http_mode == 0 && p->auto_h3_active) {
        uint64_t udp_drops = 0;
        bool drops_available = false;
#if HAVE_SOCKET_PROBES
        for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
            const struct curl_socket_info *s = &ctx->sockets[n];
            if (s->fd != CURL_SOCKET_BAD && !s->tcp && s->udp_drops >= 0) {
                udp_drops += (uint64_t)s->udp_drops;
                drops_available = true;
            }
        }
#endif
        struct mp_curl_h3_window w = {
            .end_ns = now,
            .worker_cpu = ctx->worker_cpu,
            .worker_cpu_available = ctx->worker_cpu_available,
            .udp_drops = udp_drops,
            .udp_drops_available = drops_available,
        };
        int revert = mp_curl_h3_revert(&p->h3_watch, &w);
        if (revert != MP_CURL_REASON_NONE) {
            MP_INFO(p, "reverting automatic HTTP/3 (reason %d)\n", revert);
            p->auto_h3_active = false;
            p->pool_transition = true;
            p->last_reason = revert;
            origin_limit(p->origin, 30);
        }
    }

    // 2. Smart HTTP version selection in auto mode (http_mode == 0) over HTTPS.
    if (p->main_playback && p->http_mode == 0 && tls && !p->control_phase) {
        int effective_proto = p->evidence_http ? p->evidence_http : p->primary_ref.http_version;
        bool deficit = ctx->media_bitrate > 0 && ctx->capacity > 0
            && (double)ctx->capacity < 1.75 * ctx->media_bitrate / 8.0;
        // A measured shortfall, not response delay: a slow server answers
        // every request late whatever socket carries it.
        bool h2_hol = h2_prefix_shortfall ||
            (effective_proto == 20 && tcp_conns <= 1 && deficit);
        int requests = h2_prefix_shortfall ? p->lane_limit : p->selected_requests;
        bool multi_socket_needed = mp_curl_use_multiple_tcp_connections(
            requests, effective_rtt_ms, ctx->media_bitrate, path_window(p), h2_hol) &&
            origin_count(p, 0, now) != 1;

        // Check whether Alt-Svc HTTP/3 is eligible via curl_policy.
        if (multi_socket_needed && !p->http_limit && !p->auto_h3_active && p->h3_advertised &&
            !p->udp_limited && !p->auto_h3_refused) {
            struct mp_curl_capabilities cap;
            mp_curl_get_capabilities(&cap);
            int64_t cooldown_until = 0;
            origin_h3_state(p->origin, &cooldown_until);
            // The whole buffer must be free now. Otherwise ask again later
            // instead of being refused for the rest of the film.
            uint64_t udp_avail = mp_curl_budget_socket_available(&ctx->budget) / MP_CURL_RMEM_FACTOR;
            if (udp_avail < mp_curl_udp_receive_bytes(ctx->media_bitrate, ctx->lateness_p99_ms))
                udp_avail = 0;
            if (ctx->host_rmem_max > 0)
                udp_avail = MPMIN(udp_avail, (uint64_t)ctx->host_rmem_max);
            struct mp_curl_h3_input h3_in = {
                .now_ns = now,
                .cooldown_until_ns = cooldown_until,
                .prefer_h3 = false,
                .https = true,
                .http3_supported = cap.http3,
                .capability_evidence = p->h3_advertised,
                .rtt_available = effective_rtt_ms > 0,
                .h2_head_of_line = h2_hol,
                .counts_settled = !p->startup && p->capacity_samples >= 1,
                .ranges_settled = !p->startup,
                .rtt_ms = effective_rtt_ms,
                .tcp_capacity_bytes_per_second = (double)ctx->capacity,
                .demand_bps = ctx->media_bitrate,
                .worker_cpu_available = ctx->worker_cpu_available,
                .tcp_cpu_available = ctx->protocol_metrics[1].cpu_available,
                .constrained = ctx->budget.baseline <= (4 << 20),
                .worker_cpu = ctx->worker_cpu,
                .tcp_cpu_ns_per_byte = ctx->protocol_metrics[1].cpu_ns_per_ordered_byte,
                .hw_aes = cap.hw_aes > 0, // unknown is not a yes
                .quic_batching = cap.quic_batching,
                .udp_buffer_available = udp_avail > 0,
                .udp_effective_bytes = udp_avail,
                .scheduling_lateness_p99_ms = ctx->lateness_available ? ctx->lateness_p99_ms : 0,
            };
            struct mp_curl_policy_decision h3_dec = mp_curl_h3_eligible(&h3_in);
            if (h3_dec.eligible) {
                MP_INFO(p, "promoting auto HTTPS stream to HTTP/3 (rtt %.0f ms)\n", effective_rtt_ms);
                p->auto_h3_active = true;
                p->auto_prefer_h1 = false;
                p->pool_transition = true;
                p->last_reason = MP_CURL_REASON_PROTOCOL;
            }
        }

        // Escape the HTTP/2 single-TCP-socket trap: when multiple physical
        // sockets are needed to beat IW10 slow-start or per-socket windows,
        // switch dynamic transfers to parallel HTTP/1.1 connections.
        if (!p->auto_h3_active && multi_socket_needed && !p->auto_prefer_h1) {
            MP_INFO(p, "switching auto HTTPS stream to multi-socket HTTP/1.1 "
                       "(requests=%d rtt=%.0fms ttfb=%.0fms tcp_conns=%d prefix_shortfall=%d)\n",
                    requests, effective_rtt_ms, p->ttfb_ms, tcp_conns, h2_prefix_shortfall);
            p->auto_prefer_h1 = true;
            p->last_reason = MP_CURL_REASON_PROTOCOL;
            int active_dynamic = 0;
            for (int n = 0; n < p->num_requests; n++) {
                if (p->requests[n].ref.pool)
                    active_dynamic++;
                else
                    p->requests[n].ref.fresh_connection = true;
            }
            if (active_dynamic > 0) {
                p->pool_transition = true;
                p->generation++;
                p->transitioning = p->learning_active;
                reset_phase(p, now);
            } else {
                // No dynamic transfers are in flight yet; switch p->pool right
                // now so every dynamic handle (and future seek) opens clean
                // HTTP/1.1 sockets isolated from primary_ref's HTTP/2 pool.
                select_stream_pool(p);
                begin_http1(p, now);
            }
        }
    }
}

static void end_control_phase(struct priv *p)
{
    if (p->control_phase && p->controller.active_profile.range_bytes) {
        p->segment_size = p->controller.active_profile.range_bytes;
        // A trial shares its batch among the larger of its two counts.
        p->segment_lanes = MPMAX(p->controller.active_profile.requests, p->controller.baseline);
    }
    p->control_phase = false;
    if (p->phase_reservation) {
        mp_curl_budget_release_raw(&p->ctx->budget, p->phase_reservation);
        p->phase_reservation = 0;
    }
    if (p->ctx->experiment_stream == p->stream_id)
        p->ctx->experiment_stream = 0;
}

static void update_adaptation(struct priv *p)
{
    struct curl_ctx *ctx = p->ctx;
    int64_t now = mp_time_ns();
    learning_tick(p, now);
    if (!p->phase_wall_ns)
        reset_phase(p, now);
    struct mp_curl_observation o = stream_observation(p, now);
    if (p->nearby) {
        if (now - p->phase_wall_ns < MP_TIME_S_TO_NS(1))
            return;
        if (ctx->stream_id == p->stream_id) {
            ctx->selected_requests = p->selected_requests;
            if (p->phase_active_ns && !o.blocked) {
                ctx->capacity = o.capacity;
                ctx->capacity_samples = ++p->capacity_samples;
            }
        }
        reset_phase(p, now);
        return;
    }
    if (o.max_requests > 16 && !o.fixed_requests) {
        bool independent = (film_version(p) == 11 || p->split_h2) && !ctx->configured.app_hidden &&
            !p->seek_pending && atomic_load_explicit(&ctx->active_streams, memory_order_relaxed) == 1;
        o.max_requests = mp_curl_playback_limit(o.max_requests, o.requests, o.demand_bps,
                                                shortest_rtt_ms(p), independent);
    }
    mp_curl_controller_tick(&p->controller, &o);
    bool refill = p->controller.refill_ns == now;
    bool complete = p->control_phase && p->control_started_ns && p->ordered_pos >= p->control_end;
    bool ordinary = !p->control_phase && !p->startup && !p->transitioning &&
        p->phase_active_ns >= MP_TIME_S_TO_NS(1.5) && p->phase_completed >= p->selected_requests * 2;
    int selected = p->selected_requests;
    // A refill ends an interval too. Publish its ordered rate before
    // resetting the clock, without recording a trial or a winner.
    bool measured = refill && p->phase_active_ns >= MP_TIME_S_TO_NS(1) && o.capacity > 0;
    if (complete || ordinary || measured) {
        if (ctx->stream_id == p->stream_id && !o.blocked && !o.foreign) {
            // QUIC can keep making progress yet miss the playback deadline
            // by a wide margin. Drain once, then try TCP for this stream.
            // A slow path alone is not evidence of a broken origin.
            double demand = MPMAX(ctx->media_bitrate, file_average(ctx)) / 8;
            if (ordinary && o.profile.http_version == 30 && !p->http_limit &&
                ctx->capacity > 0 && ctx->capacity < demand && o.capacity < demand &&
                !o.paused && !o.seeking && !o.cache_target_reached && o.consumer_progress)
            {
                p->http_limit = 20;
                p->auto_h3_active = false;
                p->http_fallbacks++;
                p->last_reason = MP_CURL_REASON_H3_PATH;
                p->pool_transition = true;
            }
            struct mp_curl_concurrency_metrics *point = &ctx->concurrency[selected - 1];
            point->capacity_bytes_per_second = o.capacity;
            point->ttfb_ms = p->ttfb_ms;
            point->samples++;
            ctx->capacity = o.capacity;
            ctx->capacity_samples = ++p->capacity_samples;
        }
    }
    if (refill && p->controller.reason == MP_CURL_REASON_PROTOCOL)
        evaluate_auto_transport(p, now, true);
    if (!refill && (complete || ordinary)) {
        selected = mp_curl_controller_decide(&p->controller, &o);
        if (p->controller.last_trial.ended_ns > ctx->last_trial.ended_ns)
            ctx->last_trial = p->controller.last_trial;
    }
    if (p->controller.action == MP_CURL_CANCEL_SUFFIX)
        rescue_stalled_range(p, now);
    bool start = p->controller.action == MP_CURL_START_PHASE && p->controller.experiment &&
        (!p->control_phase || p->control_start != p->controller.phase_start);
    if (start) {
        uint64_t reserve = p->controller.required_raw_bytes;
        if (o.constrained && p->controller.consuming && o.consumer_progress)
            reserve = MPMIN(reserve, o.free_raw_bytes);
        if (ctx->experiment_stream && ctx->experiment_stream != p->stream_id) {
            p->controller.experiment = false;
            p->controller.action = MP_CURL_DEFER;
            p->controller.reason = MP_CURL_REASON_POOL;
        } else if (!p->control_phase && (reserve > o.free_raw_bytes ||
                   !mp_curl_budget_reserve_raw(&ctx->budget, reserve))) {
            p->controller.experiment = false;
            p->controller.action = MP_CURL_DEFER;
            p->controller.reason = MP_CURL_REASON_RAW_MEMORY;
        } else {
            if (!p->control_phase)
                p->phase_reservation = reserve;
            ctx->experiment_stream = p->stream_id;
            p->control_phase = true;
            p->control_start = p->controller.phase_start;
            p->control_end = p->controller.phase_end;
            p->control_started_ns = 0;
            p->control_lag = 0;
            p->segment_size = p->controller.trial_range_bytes;
            selected = p->controller.target_requests;
            p->generation++;
            p->transitioning = p->learning_active;
            reset_phase(p, now);
        }
    }
    if (p->controller.action == MP_CURL_RESTORE ||
        (p->control_phase && !p->controller.experiment)) {
        selected = p->controller.target_requests ? p->controller.target_requests : selected;
        end_control_phase(p);
        // A restore is one decision. Do not replay the previous count
        // when a seek has since opened a larger batch.
        if (p->controller.action == MP_CURL_RESTORE)
            p->controller.action = MP_CURL_HOLD;
    }
    p->urgency = p->controller.urgency;
    if (!p->http_limit)
        p->last_reason = p->controller.reason;
    // A refusal can lower the ceiling in the middle of a trial. Its old
    // baseline is no longer an admissible target when the trial retires.
    selected = MPMIN(selected, p->lane_limit);
    if (selected != p->selected_requests) {
        MP_INFO(p, "streaming requests: %d -> %d (reason %d)\n",
                p->selected_requests, selected, p->last_reason);
        p->before_widen = selected > 16 && selected > p->selected_requests ? p->selected_requests : 0;
        p->selected_requests = selected;
        // Only a measured phase needs a distinct generation. The fill
        // loop can use extra slots now or retire excess slots on completion.
        if (!start)
            reset_phase(p, now);
    }
    if (complete || ordinary)
        reset_phase(p, now);
    if (ctx->stream_id == p->stream_id)
        ctx->selected_requests = p->selected_requests;
}

// A refused primary waits for its new link. Only refresh_link() starts it
// again, and it drops the queue as well.
static void defer_fallback(struct priv *p)
{
    if (p->deferred != refresh_link)
        p->deferred = fallback_dynamic;
}

// Start (or retry) the transfer of a range on an idle slot. With a strong
// validator a retry resumes after the bytes already stored; without one it
// re-reads the whole range and verifies the stored prefix.
static bool start_range_transfer(struct dynamic_request *request,
                                 struct range_desc *range)
{
    struct priv *p = request->ref.p;
    // Descriptors are cheap. Allocate the easy and its TLS state only for
    // lanes actually used by this stream.
    if (!request->curl) {
        request->curl = setup_curl(&request->ref);
        if (!request->curl) {
            defer_fallback(p);
            return false;
        }
    }
    size_t from = p->validator ? range->received : 0;
    request->range = range;
    request->served_at_start = p->served_ranges;
    request->fetch_pos = from;
    request->length = range->end - range->start;
    request->response_ok = false;
    bool racing = range->request && range->request != request;
    if (racing)
        range->challenger = request;
    else
        range->request = request;
    if (p->control_phase && !p->control_started_ns && range->start >= p->control_start)
        p->control_started_ns = mp_time_ns();

    char text[64];
    snprintf(text, sizeof(text), "%" PRIu64 "-%" PRIu64,
             range->start + from, range->end - 1);
    curl_easy_setopt(request->curl, CURLOPT_RANGE, text);
    request->ref.fresh_connection |= range->fresh_connection;
    range->fresh_connection = false;
    request->ref.expected_id = p->heavy_path && !request->ref.fresh_connection ? next_connection(p) : 0;
    CURLMcode result = start_transfer(&request->ref);
    if (result != CURLM_OK) {
        request->range = NULL;
        if (racing) {
            range->challenger = NULL;
            return false;
        }
        range->request = NULL;
        MP_WARN(p, "could not schedule parallel range: %s\n",
                curl_multi_strerror(result));
        defer_fallback(p);
        return false;
    }
    MP_TRACE(p, "prefetching range %" PRIu64 "-%" PRIu64 "\n",
             range->start + from, range->end - 1);
    return true;
}

// Give up this transfer and ask for what it still owes. Only possible where
// the next byte is known. Keep the ring, the validator, every published range
// and the reader's position.
static bool ask_anew(struct curl_handle_ref *ref)
{
    struct priv *p = ref->p;
    if (p->stream_error || atomic_load(&p->aborted))
        return false;
    if (ref->kind == CURL_HANDLE_DYNAMIC) {
        struct dynamic_request *request = (struct dynamic_request *)ref;
        struct range_desc *range = request->range;
        if (range == &p->primary_suffix) {
            bool alone = copy_goes_on(p);
            cancel_primary_suffix(p);
            if (alone) {
                p->request_start += p->request_received;
                start_request(p);
            }
            return true;
        }
        cut_transfer(ref);
        request->range = NULL;
        if (range && range->challenger && (range->challenger == request || range->request == request)) {
            // The other one goes on with the same bytes.
            if (range->request == request)
                range->request = range->challenger;
            range->challenger = NULL;
        } else if (range && range->request == request && !range->complete) {
            start_range_transfer(request, range);
        }
        // All bytes can be here and only the end of the reply missing.
        check_dynamic_eof(p);
    } else if (ref->kind == CURL_HANDLE_PRIMARY && (!p->probed || p->seekable)) {
        cut_transfer(ref);
        mp_mutex_lock(&p->mtx);
        p->paused = false;
        mp_mutex_unlock(&p->mtx);
        end_ring_wait(p);
        if (p->response_ok && p->primary_end &&
            p->request_start + p->request_received == p->primary_end)
        {
            on_done(p, CURLE_OK);
            return true;
        }
        p->request_start += p->request_received;
        start_request(p);
    } else {
        return false;
    }
    ref->asked_anew = true;
    return true;
}

// After the loop was away, give a transfer one second to show that it lives.
// What the system had already taken in does not count.
static bool in_doubt(struct curl_handle_ref *ref, int64_t now)
{
    const int64_t second = MP_TIME_S_TO_NS(1);
    if (!ref->pool || !ref->doubt_ns || (ref->kind == CURL_HANDLE_PRIMARY && ref->p->paused))
        return false;
    bool alive = ref->last_progress_ns - ref->doubt_ns >= second;
    if (!alive && now - MPMAX(ref->doubt_ns, ref->last_progress_ns) < second)
        return true;
    ref->doubt_ns = 0;
    if (!alive)
        ask_anew(ref);
    return false;
}

static bool ask_silent_anew(struct priv *p, int64_t now)
{
    bool doubt = in_doubt(&p->primary_ref, now);
    for (int n = 0; n < p->num_requests; n++)
        doubt |= in_doubt(&p->requests[n].ref, now);
    return doubt;
}

// The pool flush marks attached sockets for retirement but leaves transfers
// on them, so after a sleep all are asked anew at once.
static void resume_network(struct curl_ctx *ctx, int64_t now)
{
    retire_connections(ctx);
    while (ctx->preconnects)
        finish_preconnect(ctx, ctx->preconnects, false);
    ctx->preconnect_origin[0] = '\0';
    ctx->pause_serial++;
    ctx->last_trial = (struct mp_curl_trial){0};
    memset(ctx->traffic.bucket_bytes, 0, sizeof(ctx->traffic.bucket_bytes));
    for (int i = 0; i < MP_CURL_MAX_LANES; i++)
        memset(ctx->lanes[i].bucket_bytes, 0, sizeof(ctx->lanes[i].bucket_bytes));
    for (struct priv *p = ctx->streams; p; p = p->metric_next) {
        clear_warm_requests(p, 0);
        fail_tail(p);
        if (p->stream_error || atomic_load(&p->aborted))
            continue;
        if (p->controller.experiment)
            p->selected_requests = MPCLAMP(p->controller.baseline, 1, p->lane_limit);
        end_control_phase(p);
        p->controller = (struct mp_curl_controller){0};
        p->capacity_samples = p->answers = 0;
        p->last_body_ns = 0;
        p->least_ttfb_ms = p->least_ttfb_before_ms = p->ttfb_ms = 0;
        p->connect_rtt_ms = p->body_rate = 0;
        p->range_grant = 0;
        p->heavy_path = p->nearby = false;
        p->primary_response_ns = 0;
        p->startup_ns = now;
        if (ctx->stream_id == p->stream_id)
            select_measured_stream(p);
        reset_phase(p, now);
        if (p->primary_ref.pool)
            ask_anew(&p->primary_ref);
        for (int n = 0; n < p->num_requests; n++) {
            if (p->requests[n].ref.pool)
                ask_anew(&p->requests[n].ref);
        }
    }
    for (int i = 0; i < MP_CURL_MAX_SOCKETS; i++) {
        struct curl_socket_info *s = &ctx->sockets[i];
        s->flight = (struct mp_curl_flight){0};
        s->max_window = s->num_readings = 0;
        s->window_exercised = false;
        mp_curl_clear_tcp_state(&s->state);
    }
}

// A socket can disappear before the first header or the next socket sample.
// curl keeps the local address on the easy handle even after the close.
// Compare only with a newer connection that has actually delivered bytes.
static bool old_path(struct curl_handle_ref *ref)
{
    struct priv *p = ref->p;
    if (ref->socket && ref->socket->connection_id == ref->connection_id &&
        elsewhere(p, ref->socket))
        return true;
    if (!p->serving_local[0] || (p->serving_connection >> 32) != ref->pool_id ||
        ref->connection_id >= p->serving_connection)
        return false;
    char *local = NULL;
    curl_easy_getinfo(ref->handle, CURLINFO_LOCAL_IP, &local);
    return local && local[0] && strcmp(local, p->serving_local) != 0;
}

// A firewall can drop the separate connections without a word, and a server
// can queue them behind the first one, which stays open and idle. Curl's own
// timeout takes longer than the viewer waits.
static void leave_unanswered_connections(struct priv *p, int64_t now)
{
    if (!only_first_served(p) || p->ctx->playback_paused || p->stream_error)
        return;
    bool tls = !strncmp(p->url, "https://", 8);
    bool waiting = false, connected = false;
    int64_t started = 0;
    // The first request after a jump (-1) goes there like the others.
    for (int n = -1; n < p->num_requests; n++) {
        struct dynamic_request *r = n < 0 ? NULL : &p->requests[n];
        struct curl_handle_ref *ref = r ? &r->ref : &p->primary_ref;
        if (!ref->pool || (r && r->range == &p->primary_suffix))
            continue;
        if ((r && (!r->range || r->range->challenger)) || ref->first_byte_ns)
            return;
        curl_off_t done = 0;
        curl_easy_getinfo(ref->handle, tls ? CURLINFO_APPCONNECT_TIME_T : CURLINFO_CONNECT_TIME_T, &done);
        connected |= done > 0;
        started = MPMAX(started, ref->started_ns);
        waiting = true;
    }
    // Connected ones may only wait for a slow disk. Opening a connection takes
    // round trips alone, and one packet of it may be lost.
    double rtt = MPMAX(p->connect_rtt_ms, shortest_rtt_ms(p));
    int64_t wait = MP_TIME_MS_TO_NS(connected ? MPMAX(4000, 6 * MPMAX(p->ttfb_ms, rtt))
                                              : 1000 + 6 * rtt);
    if (!waiting || now - started < wait)
        return;
    for (int n = 0; n < p->num_requests; n++) {
        struct dynamic_request *r = &p->requests[n];
        struct range_desc *range = r->range;
        if (!r->ref.pool || range == &p->primary_suffix)
            continue;
        cut_transfer(&r->ref);
        r->range = NULL;
        range->request = NULL;
        range->retry_pending = true;
        p->retry.pending++;
        p->ctx->retry_attempts++;
    }
    bool primary = p->primary_ref.pool;
    if (primary) {
        cut_transfer(&p->primary_ref);
        if (!p->retry.primary)
            p->retry.pending++;
        p->retry.primary = true;
        p->ctx->retry_attempts++;
    }
    p->unanswered = true;
    rejoin_first_connection(p, now);
    if (primary)
        start_request(p);
}

// Some HTTP/1.1 servers queue new sockets behind an existing keep-alive
// connection. Return only unanswered ranges to the queue, so that the
// connection which did deliver can pick them up in order.
static void release_queued_connections(struct priv *p, int64_t now)
{
    // With none of them served, leave_unanswered_connections() decides.
    if (film_version(p) != 11 || p->selected_requests < 2 || only_first_served(p) ||
        p->ctx->playback_paused || p->retry.pending || p->stream_error)
        return;
    int64_t wait = MP_TIME_MS_TO_NS(MPMAX(1500, 6 * MPMAX(p->ttfb_ms, p->connect_rtt_ms)));
    int queued = 0;
    // The opening batch waits for its first range. When that one is queued
    // nothing else gets served, so one finished range has to be enough.
    int served = now - p->last_body_ns >= wait ? 1 : 2;
    for (int n = 0; n < p->num_requests; n++) {
        struct dynamic_request *r = &p->requests[n];
        struct range_desc *range = r->range;
        if (!r->ref.pool || !range || range == &p->primary_suffix || range->challenger ||
            r->ref.first_byte_ns ||
            p->served_ranges - r->served_at_start < served || now - r->ref.started_ns < wait)
            continue;
        // A delayed reply on an admitted connection is not a server
        // limit. Only release a new connection while this same stream
        // completes other ranges. The usual transfer timeout still applies.
        long opened = 0;
        if (curl_easy_getinfo(r->ref.handle, CURLINFO_NUM_CONNECTS, &opened) || !opened)
            continue;
        cut_transfer(&r->ref);
        r->range = NULL;
        range->request = NULL;
        range->retry_pending = true;
        p->retry.pending++;
        p->ctx->retry_attempts++;
        if (!old_path(&r->ref))
            queued++;
    }
    if (queued) {
        // A lost packet looks the same. Only a second one soon after it is
        // a lesson, for other streams too, or any beside a known limit.
        if (now - p->queued_ns > MP_TIME_S_TO_NS(30))
            p->queued_connections = 0;
        p->queued_ns = now;
        p->queued_connections += queued;
        if (p->queued_connections > 1 || p->lane_limit < p->opts->parallel_requests)
            limit_lanes(p, p->selected_requests - queued, now);
        if (p->queued_connections > 1)
            origin_connections(p, p->lane_limit, now);
    }
}

static void retire_stale_batch(struct curl_handle_ref *ref)
{
    struct curl_ctx *ctx = ref->p->ctx;
    if (ref->started_ns > ctx->retired_ns)
        retire_connections(ctx);
}

static bool reused_connection(CURL *curl)
{
    long opened = 0;
    char *local = NULL;
    curl_easy_getinfo(curl, CURLINFO_LOCAL_IP, &local);
    return local && local[0] &&
        !curl_easy_getinfo(curl, CURLINFO_NUM_CONNECTS, &opened) && !opened;
}

// A router may silently forget every idle connection together. A seek or
// a single lane has no competing request to tell us the route still works.
// Keep the longer grace unless the only nearby lane is about to run
// dry. Never interrupt a new handshake.
static bool silent_reuse(struct curl_handle_ref *ref, int64_t now)
{
    struct priv *p = ref->p;
    double usual = MPMAX(p->ttfb_ms, p->connect_rtt_ms);
    bool urgent = ref->kind == CURL_HANDLE_DYNAMIC && p->nearby &&
                  p->selected_requests == 1 && p->ctx->buffer_seconds < 1;
    if (!ref->pool || ref->first_byte_ns ||
        now - ref->started_ns < MP_TIME_MS_TO_NS(MPMAX(urgent ? 800 : 3000, 6 * usual)) ||
        !reused_connection(ref->handle))
        return false;
    // A slow stream on a busy multiplexed socket says nothing about
    // the health of the connection.
    if (film_version(p) >= 20 && now - p->last_body_ns < MP_TIME_S_TO_NS(3))
        return false;
    long status = 0;
    curl_off_t ready = 0;
    curl_easy_getinfo(ref->handle, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(ref->handle, CURLINFO_PRETRANSFER_TIME_T, &ready);
    return !status && ready > 0;
}

#if HAVE_SOCKET_PROBES
// Curl tells nothing of a connection until TLS is through as well, and the
// server may take its time for that. So ask the system about the socket.
static bool connected(const struct curl_socket_info *socket)
{
    struct sockaddr_storage peer;
    socklen_t length = sizeof(peer);
    return !getpeername(socket->fd, (struct sockaddr *)&peer, &length);
}

static int64_t connect_wait(struct priv *p)
{
    return MP_TIME_MS_TO_NS(MPMAX(100, 4 * shortest_rtt_ms(p)));
}
#endif

// A slow machine can be long in sending the first packet after the socket is
// open. Count from the first look after that, whoever needs the piece.
static void look_at_connects(struct priv *p, int64_t now)
{
#if HAVE_SOCKET_PROBES
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *socket = &p->ctx->sockets[n];
        if (socket->fd == CURL_SOCKET_BAD || !socket->opener || socket->unconnected_ns || connected(socket))
            continue;
        socket->unconnected_ns = now;
        p->connect_due_ns = now + connect_wait(p);
    }
#endif
}

// TCP waits a whole second before it repeats the first packet of a
// connection. On a short path ask elsewhere long before that, but not for a
// third time.
static bool connect_overdue(struct curl_handle_ref *ref, int64_t now)
{
#if HAVE_SOCKET_PROBES
    struct priv *p = ref->p;
    double rtt_ms = shortest_rtt_ms(p);
    if (!ref->pool || ref->first_byte_ns || !(rtt_ms > 0 && rtt_ms <= 100) ||
        p->reconnected || p->requests_before_refusal || p->lane_limit < p->opts->parallel_requests)
        return false;
    // None yet: the name is looked up, or the request waits for room.
    int64_t since = 0;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *socket = &p->ctx->sockets[n];
        if (socket->fd == CURL_SOCKET_BAD || !socket->tcp || socket->opener != ref->handle ||
            socket->opened_ns < ref->started_ns)
            continue;
        if (connected(socket))
            return false;
        if (!socket->unconnected_ns)
            socket->unconnected_ns = now;
        since = MPMAX(since, socket->unconnected_ns);
    }
    if (!since)
        return false;
    int64_t due = since + connect_wait(p);
    if (now < due)
        p->connect_due_ns = due;
    return now >= due;
#else
    return false;
#endif
}

static void rescue_primary(struct priv *p, int64_t now)
{
    if (p->stream_error || atomic_load(&p->aborted) || (p->probed && !p->seekable))
        return;
    bool overdue = connect_overdue(&p->primary_ref, now);
    if (!overdue && !silent_reuse(&p->primary_ref, now))
        return;
    if (!overdue)
        retire_stale_batch(&p->primary_ref);
    else
        p->reconnected = p->primary_ref.handle;
    cut_transfer(&p->primary_ref);
    p->primary_ref.fresh_connection = !overdue;
    p->ctx->retry_attempts++;
    start_request(p);
}

// A refusal rules out opening more connections. It need not strand a
// validated suffix when a faster connection has finished the work behind it.
// libcurl can take any idle socket. All of them must be fast enough.
static bool faster_idle_connection(struct priv *p, int64_t now, double rate)
{
    if (film_version(p) != 11 || p->ctx->active_requests >= p->lane_limit)
        return false;
    for (int n = 0; n < p->num_requests; n++) {
        const struct dynamic_request *r = &p->requests[n];
        if (r->ref.pool && r->range && r->range->challenger)
            return false;
    }
    bool idle = false;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *s = &p->ctx->sockets[n];
        if (s->fd == CURL_SOCKET_BAD || s->http_version != 11 || !s->connection_id ||
            (s->connection_id >> 32) != p->pool_id || elsewhere(p, s))
            continue;
        bool busy = false;
        for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next) {
            if (ref->pool == p->pool && !ref->connection_id)
                return false;
            busy |= ref->connection_id == s->connection_id;
        }
        if (busy)
            continue;
        if (now - s->flight.last_ns > MP_TIME_S_TO_NS(5) || s->last_rate < 2 * rate)
            return false;
        idle = true;
    }
    return idle;
}

static bool race_head(struct priv *p, struct dynamic_request *spare, struct range_desc *head)
{
    spare->ref.fresh_connection = false;
    if (!start_range_transfer(spare, head))
        return false;
    head->rescued = true;
    p->phase_raced = true;
    p->last_reason = MP_CURL_REASON_HOL;
    p->ctx->competing_requests++;
    return true;
}

// A single nearby connection cannot be overtaken. Give it a quarter
// second without progress, or a body too slow to finish on the reserve.
static bool rescue_nearby(struct priv *p, struct range_desc *head, int64_t now)
{
    if (!p->nearby || p->selected_requests != 1 || p->lane_limit < 2 ||
        p->lane_limit < p->opts->parallel_requests || p->retry.pending ||
        p->ctx->background_network || p->ctx->configured.app_hidden ||
        p->control_phase || p->transitioning || p->pool_transition ||
        film_version(p) != 11 || p->paused || tail_running(p))
        return false;
    const struct mp_curl_playback_state *state = &p->ctx->playback_state;
    if (state->max_fw_bytes > 0 && state->fw_bytes >= .9 * state->max_fw_bytes)
        return false;
    struct dynamic_request *r = head ? head->request : NULL;
    const struct curl_handle_ref *ref = r ? &r->ref : &p->primary_ref;
    // A queued GET can wait for the disk. Until its first byte only
    // the normal connection and unanswered-request timers apply.
    if (!ref->pool || ref->blocked || (r && !ref->first_byte_ns) ||
        (!r && (!p->response_ok || p->primary_suffix.rescued)))
        return false;
    uint64_t left = r ? r->length - r->fetch_pos
                      : p->primary_end - p->request_start - p->request_received;
    double body = MP_TIME_NS_TO_S(now - ref->first_byte_ns);
    double demand = p->ctx->media_bitrate / 8;
    // An unvalidated queue entry must start over. Spend that extra
    // traffic only when there is less than a second left to play.
    // The ordinary unknown-rate ramp needs its slots for distinct pieces.
    if (!p->validator && (r ? p->ctx->buffer_seconds >= 1 : !p->played && demand <= 0))
        return false;
    bool trickle = ref->first_byte_ns && body >= .25 && demand > 0 &&
                   left * body > ref->received * (p->ctx->buffer_seconds + left / demand);
    // A disk waking up before the first headers says nothing about the
    // connection carrying the body. Start the clock at that reply.
    int64_t progress = r ? ref->last_progress_ns
                         : MPMAX(ref->last_progress_ns, p->primary_response_ns);
    if (!left || (!trickle && (p->ctx->buffer_seconds >= 1 ||
                               now - progress < MP_TIME_MS_TO_NS(250))))
        return false;
#if HAVE_SOCKET_PROBES
    // A busy receiver may simply not have read what has arrived.
    if (ref->socket && ref->socket->fd != CURL_SOCKET_BAD &&
        ref->socket->connection_id == ref->connection_id) {
        struct mp_curl_tcp_state tcp = {0};
        mp_curl_read_tcp(ref->socket->fd, &tcp);
        if (tcp.link.unread > 0)
            return false;
    }
#endif
    // The primary feeds the ring, not a queue entry. The reader only
    // frees more space here. No other writer can overtake this suffix.
    if (!r) {
        mp_mutex_lock(&p->mtx);
        bool fits = left <= p->buffer_size - p->count;
        mp_mutex_unlock(&p->mtx);
        if (!fits)
            return false;
        head = &p->primary_suffix;
        head->start = p->primary_end - left;
        head->end = p->primary_end;
    }
    for (int n = 0; n < p->num_requests; n++) {
        struct dynamic_request *spare = &p->requests[n];
        if (spare->ref.pool || (!n && p->primary_ref.pool))
            continue;
        return race_head(p, spare, head);
    }
    return false;
}

// Rescue only the required prefix, once per range. Existing validator and
// prefix verification rules still govern the suffix. Never publish a duplicate.
static void rescue_stalled_range(struct priv *p, int64_t now)
{
    if (p->ctx->playback_paused || !p->dynamic_started || p->retry.resume_ns ||
        p->stream_error || atomic_load(&p->aborted))
        return;
    mp_mutex_lock(&p->mtx);
    struct range_desc *head = p->range_count ? &p->ranges[p->range_head] : NULL;
    bool needed = head && !head->complete && !head->rescued && p->queue_open;
    bool overtaken = needed && stream_reorder(p) > 0;
    uint64_t readable = stream_readable(p);
    mp_mutex_unlock(&p->mtx);
    if (!needed || !head->request || !head->request->ref.pool) {
        if (!p->primary_done)
            rescue_nearby(p, NULL, now);
        return;
    }
    if (rescue_nearby(p, head, now))
        return;
    struct dynamic_request *request = head->request;
    // A new HTTP/1.1 connection can be waiting for admission. Leave
    // unanswered requests to release_queued_connections and curl's
    // transfer timeout. Reissuing on another new socket loses the
    // evidence that other ranges finished while this one was waiting.
    // One that has served before is admitted. A router may have dropped
    // it while it was idle, so replace it well before that timeout.
    bool overdue = connect_overdue(&request->ref, now);
    if (overdue || silent_reuse(&request->ref, now)) {
        if (!overdue)
            retire_stale_batch(&request->ref);
        else
            p->reconnected = request->ref.handle;
        head->rescued = true;
        cut_transfer(&request->ref);
        request->ref.fresh_connection = !overdue;
        p->ctx->retry_attempts++;
        start_range_transfer(request, head);
        return;
    }
    // Replacing a silent socket above needs no extra lane. A waiting
    // retry may itself need that socket to finish before it can run.
    if (p->retry.pending || p->selected_requests < 2 ||
        (film_version(p) == 11 && !request->ref.first_byte_ns))
        return;
    double rates[MP_CURL_MAX_LANES];
    int count = 0;
    for (int n = 0; n < p->opts->parallel_requests; n++) {
        double rate = p->ctx->lane_capacity[n];
        if (n != request->ref.lane && rate > 0) {
            int at = count++;
            while (at > 0 && rates[at - 1] > rate) {
                rates[at] = rates[at - 1];
                at--;
            }
            rates[at] = rate;
        }
    }
    if (!count)
        return;
    double rtt = .05;
#if HAVE_SOCKET_PROBES
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *socket = &p->ctx->sockets[n];
        if (socket->connection_id == request->ref.connection_id && socket->state.rtt_us >= 0)
            rtt = socket->state.rtt_us / 1e6;
    }
#endif
    // Far away a new connection needs several round trips for the same bytes.
    // The next one that gets free is sooner there: see rescue_head.
    const struct mp_curl_flight *idle = NULL;
    if (p->heavy_path)
        next_flight(p, now, MP_TIME_S_TO_NS(rtt), 1, NULL, &idle);
    double remaining = head->end - head->start - head->received;
    double replacement = 2 * rtt + p->ttfb_ms / 1000 + remaining / rates[count / 2];
    double quiet = MP_TIME_NS_TO_S(now - request->ref.last_progress_ns);
    double demand = p->ctx->media_bitrate / 8;
    if (overtaken && p->validator && demand > 0 &&
        !p->pool_transition && !request->ref.blocked &&
        !p->ctx->background_network && !p->ctx->playback_seeking &&
        p->learning_active + warm_requests(p) < p->selected_requests && request->ref.received &&
        (!p->heavy_path || idle))
    {
        // The published bytes keep feeding playback. Even an occasional
        // byte resets the inactivity clock, so compare the projected finish
        // with the time the cache and the rest of the range can buy.
        double age = MP_TIME_NS_TO_S(now - request->ref.first_byte_ns);
        double finish = remaining * age / request->ref.received;
        double deadline = p->ctx->buffer_seconds + (readable + remaining) / demand;
        bool limited = p->lane_limit < p->opts->parallel_requests;
        if (age >= MPMAX(.5, 2 * rtt) && finish > deadline && finish > 1.5 * replacement &&
            (limited ? faster_idle_connection(p, now, request->ref.received / age)
                     : !p->control_phase && !p->transitioning))
        {
            for (int n = 0; n < p->num_requests; n++) {
                struct dynamic_request *spare = &p->requests[n];
                if (spare->ref.pool || (n == 0 && p->primary_ref.pool))
                    continue;
                race_head(p, spare, head);
                return;
            }
        }
    }
    if (quiet < MPMAX(1, replacement))
        return;
    head->rescued = true;
    cut_transfer(&request->ref);
    request->ref.fresh_connection = true;
    p->last_reason = 3;
    if (request->ref.http_version >= 20)
        downgrade_http(p, &request->ref, head, CURLE_OPERATION_TIMEDOUT);
    p->ctx->retry_attempts++;
    start_range_transfer(request, head);
}

// A blocked reader can leave many finished small ranges behind the
// missing one. Grow the descriptor ring under the same lock as the
// reader. Only the curl thread holds pointers then, unless copying.
static void grow_ranges(struct priv *p)
{
    int count = p->num_ranges;
    if (p->copying || count >= 4096)
        return;
    struct range_desc *ranges = ta_znew_array(NULL, struct range_desc, 2 * count);
    if (!ranges)
        return;
    for (int n = 0; n < count; n++)
        ranges[n] = p->ranges[(p->range_head + n) % count];
    for (int n = 0; n < p->num_requests; n++) {
        struct dynamic_request *request = &p->requests[n];
        if (request->range && request->range != &p->primary_suffix) {
            int index = request->range - p->ranges;
            request->range = &ranges[(index + count - p->range_head) % count];
        }
    }
    talloc_free(p->ranges);
    p->ranges = ranges;
    p->range_head = 0;
    p->num_ranges = 2 * count;
}

// Only the curl thread changes the shared ledger. The reader advances
// consumed after copying and wakes us when it has finished a block.
static void release_range(struct priv *p, struct range_desc *range)
{
    if (!range->data.blocks || range->challenger)
        return;
    // The survivor of a lost race may still be behind the reader.
    const struct dynamic_request *request = range->request;
    size_t done = range->consumed;
    if (request && request->range == range)
        done = MPMIN(done, request->fetch_pos);
    size_t bytes = mp_curl_range_release(&range->data, done);
    if (bytes) {
        mp_curl_budget_release_raw(&p->ctx->budget, bytes);
        p->queue_allocation -= bytes;
    }
}

// Queue the next range at next_schedule, or return NULL when every queue
// entry still holds unread bytes.
static struct range_desc *queue_next_range(struct priv *p, uint64_t bytes)
{
    // Retry in queue order. A 429 can leave more holes than active lanes.
    if (p->retry.pending) {
        struct range_desc *next = NULL;
        mp_mutex_lock(&p->mtx);
        for (int n = 0; n < p->range_count; n++) {
            struct range_desc *range = &p->ranges[(p->range_head + n) % p->num_ranges];
            if (range->retry_pending && !range->request) {
                next = range;
                break;
            }
        }
        mp_mutex_unlock(&p->mtx);
        return next;
    }
    uint64_t limit = dynamic_limit(p);
    if (p->control_phase)
        limit = MPMIN(limit, p->control_end);
    if (p->next_schedule >= limit)
        return NULL;

    mp_mutex_lock(&p->mtx);
    struct range_desc *range = NULL;
    if (p->range_count < p->num_ranges) {
        range = &p->ranges[(p->range_head + p->range_count) % p->num_ranges];
        uint64_t needed = MPMIN(bytes, limit - p->next_schedule);
        release_range(p, range);
        uint64_t available = mp_curl_budget_raw_available(&p->ctx->budget);
        uint64_t sibling_reserve = MPMIN(1 << 20, p->ctx->budget.baseline / 4);
        // Demanded leading bytes may use the reserve; speculative refill
        // always leaves it for a newly blocked sibling transport.
        if (p->range_count > 0)
            available = available > sibling_reserve ? available - sibling_reserve : 0;
        if (p->control_phase)
            available += p->phase_reservation;
        available = MPMIN(available, range_room(p));
        uint64_t desired = needed;
        needed = MPMIN(needed, available);
        if (p->control_phase && needed < desired) {
            // Let the reader return the preceding batch first.
            if (!p->controller.consuming || !p->range_count || p->ctx->budget.baseline > (4 << 20))
                p->phase_invalid = true;
            mp_mutex_unlock(&p->mtx);
            return NULL;
        }
        uint64_t reserved = MPMIN(needed, p->phase_reservation);
        if (!needed || !mp_curl_budget_reserve_raw(&p->ctx->budget, needed - reserved)) {
            p->last_reason = 26;
            mp_mutex_unlock(&p->mtx);
            return NULL;
        }
        if (!mp_curl_range_init(&range->data, needed)) {
            mp_curl_budget_release_raw(&p->ctx->budget, needed - reserved);
            p->last_reason = 9;
            p->phase_invalid = true;
            mp_mutex_unlock(&p->mtx);
            return NULL;
        }
        p->phase_reservation -= reserved;
        p->queue_allocation += needed;
        p->range_count++;
        range->start = p->next_schedule;
        range->end = p->next_schedule + needed;
        range->published = 0;
        range->consumed = 0;
        range->retained = 0;
        range->complete = false;
    }
    mp_mutex_unlock(&p->mtx);
    if (!range)
        return NULL;
    range->received = 0;
    range->request = NULL;
    range->retry_count = 0;
    range->fresh_connection = false;
    range->retry_h2 = false;
    range->rescued = false;
    range->overtaken_ns = range->held_ns = 0;
    p->next_schedule = range->end;
    return range;
}

// Every range has been fetched and nothing remains to schedule.
static void check_dynamic_eof(struct priv *p)
{
    if (!p->dynamic_started || !p->primary_done ||
        p->next_schedule < dynamic_limit(p))
    {
        return;
    }
    mp_mutex_lock(&p->mtx);
    bool done = true;
    for (int n = 0; n < p->range_count; n++)
        done &= p->ranges[(p->range_head + n) % p->num_ranges].complete;
    if (done) {
        p->stream_eof = true;
        mp_cond_broadcast(&p->cond);
    }
    mp_mutex_unlock(&p->mtx);
    if (done)
        end_ring_wait(p);
}

static int open_connections(const struct priv *p)
{
    int count = 0;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *s = &p->ctx->sockets[n];
        count += s->fd != CURL_SOCKET_BAD && s->tcp && !elsewhere(p, s) &&
            (s->connection_id >> 32) == p->pool_id && s->http_version == 11;
    }
    return count;
}

// Let a normal refill open a new connection, leaving its old socket
// idle for the next seek. No extra range, no delay to the first picture.
static bool open_spare(struct priv *p, int64_t now)
{
    struct curl_ctx *ctx = p->ctx;
    const struct mp_curl_playback_state *state = &ctx->playback_state;
    int target = MPMIN(spare_connections(p), p->lane_limit - p->selected_requests);
    if (target <= 0 || p->recover_lane_ns || now < p->next_spare_ns ||
        film_version(p) != 11 || p->startup || p->seek_pending ||
        p->control_phase || !state->restart_complete || state->seeking ||
        state->user_paused || state->paused_for_cache || state->underrun || state->eof ||
        ctx->configured.app_hidden || ctx->configured.suspend_retries ||
        ctx->background_network || atomic_load_explicit(&ctx->active_streams, memory_order_relaxed) != 1)
        return false;

    double rtt = shortest_rtt_ms(p);
    if (ctx->buffer_seconds < MPMAX(1, 4 * rtt / 1000))
        return false;
    if (p->opts->spare_connections < 0) {
        if (rtt < 10 || p->selected_requests < 2)
            return false;
        target = 1;
    }
    int sockets = open_connections(p);
    if (sockets < p->selected_requests || sockets >= p->selected_requests + target)
        return false;

    // Rapidly closed keep-alives must not cause a handshake on every GET.
    p->spares_opened++;
    int failures = MPCLAMP(p->spares_opened - target, 0, 6);
    p->next_spare_ns = now + (p->spares_opened < target ? MP_TIME_MS_TO_NS(100)
                                                       : MP_TIME_S_TO_NS(1 << failures));
    return true;
}

// libcurl picks the actual connection, the oldest idle one. Queued requests
// that are not yet bound to one come first.
// A newly opened socket and a long-idle one both start with IW10.
static int idle_connections(struct priv *p, const struct curl_socket_info **free, int *pending)
{
    int count = 0;
    *pending = 0;
    for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next) {
        // One that is still connecting does not take an idle connection.
        if (ref->pool == p->pool && !ref->connection_id)
            identify_connection(ref);
        *pending += ref->pool == p->pool && !ref->connection_id;
    }
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *s = &p->ctx->sockets[n];
        if (s->fd == CURL_SOCKET_BAD || s->cut || !s->tcp || !s->connection_id ||
            (s->connection_id >> 32) != p->pool_id || elsewhere(p, s))
            continue;
        bool busy = false;
        for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next)
            busy |= ref->connection_id == s->connection_id;
        if (busy)
            continue;
        int at = count++;
        for (; at > 0 && free[at - 1]->connection_id > s->connection_id; at--)
            free[at] = free[at - 1];
        free[at] = s;
    }
    return count;
}

// The one curl takes for a request made now, or 0 if it has to connect.
static uint64_t next_connection(struct priv *p)
{
    const struct curl_socket_info *free[MP_CURL_MAX_SOCKETS];
    int pending;
    int count = idle_connections(p, free, &pending);
    return pending < count ? free[pending]->connection_id : 0;
}

// What the connection in the middle carries.
static uint64_t middle_flight(struct priv *p, int64_t now, int64_t rtt)
{
    uint64_t best[MP_CURL_MAX_SOCKETS];
    int count = 0;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *s = &p->ctx->sockets[n];
        if (s->fd == CURL_SOCKET_BAD || s->cut || !s->tcp || !s->connection_id ||
            (s->connection_id >> 32) != p->pool_id || elsewhere(p, s))
            continue;
        uint64_t bytes = mp_curl_flight_best(&s->flight, now, rtt);
        int at = count++;
        for (; at > 0 && best[at - 1] > bytes; at--)
            best[at] = best[at - 1];
        best[at] = bytes;
    }
    return count ? best[count / 2] : 0;
}

static uint64_t next_flight(struct priv *p, int64_t now, int64_t rtt, int lanes,
                            uint64_t *sum, const struct mp_curl_flight **idle)
{
    const struct curl_socket_info *free[MP_CURL_MAX_SOCKETS];
    int pending;
    int count = idle_connections(p, free, &pending);
    uint64_t cold = mp_curl_flight_bytes(NULL, now, rtt);
    uint64_t first = pending < count ? mp_curl_flight_best(&free[pending]->flight, now, rtt) : 0;
    if (idle)
        *idle = first ? &free[pending]->flight : NULL; // NULL: the next request has to connect
    if (sum) {
        *sum = 0;
        for (int n = pending; n < pending + lanes; n++)
            *sum += n < count ? mp_curl_flight_best(&free[n]->flight, now, rtt) : cold;
    }
    return first ? first : cold;
}

// Give connections already used on this origin the restart prefix.
// A slow or missing spare must not serialize the whole seek. Open more
// lanes once the old ones fall behind demand or the cache wait expires.
static bool wait_for_reuse(struct priv *p, int scheduled, int64_t now)
{
    if (!scheduled || film_version(p) != 11 || !p->learning_active ||
        p->retry.pending || p->next_schedule >= p->restart_end)
        return false;
    int used = 0;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *s = &p->ctx->sockets[n];
        if (s->fd != CURL_SOCKET_BAD && s->tcp && s->http_version == 11 &&
            s->generation <= p->restart_generation && !elsewhere(p, s) &&
            (s->connection_id >> 32) == p->pool_id)
            used++;
    }
    if (!used || used > scheduled)
        return false;
    const struct curl_handle_ref *probe = &p->primary_ref;
    double age = MP_TIME_NS_TO_S(now - p->primary_response_ns);
    double demand = p->ctx->media_bitrate / 8;
    if (!p->primary_response_ns || demand <= 0 || age * demand >= p->restart_end - p->request_start)
        return false;
    if (!probe->first_byte_ns)
        return age < MPMAX(p->ttfb_ms, shortest_rtt_ms(p)) / 1000;
    uint64_t ordered = probe->received + (p->ordered_pos - p->primary_end);
    return ordered >= age * demand;
}

// Whether a connection that is serving now will be free sooner than a new one
// could answer. What a new one fetches is overtaken by pieces further back.
static bool connection_due(struct priv *p, int64_t now)
{
    double rtt = shortest_rtt_ms(p);
    if (film_version(p) != 11 || rtt <= 0)
        return false;
    int64_t rtt_ns = MP_TIME_MS_TO_NS(rtt);
    int waiting = 0;
    for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next)
        waiting += ref->pool == p->pool && !ref->connection_id;
    bool due = false;
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *s = &p->ctx->sockets[n];
        if (s->fd == CURL_SOCKET_BAD || !s->tcp || !s->connection_id ||
            (s->connection_id >> 32) != p->pool_id || elsewhere(p, s))
            continue;
        bool busy = false;
        for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next)
            busy |= ref->connection_id == s->connection_id;
        if (!busy && --waiting < 0)
            return false; // a free one is ready
        for (int i = 0; busy && i < p->num_requests; i++) {
            const struct dynamic_request *request = &p->requests[i];
            due |= request->ref.pool && request->ref.connection_id == s->connection_id &&
                   request->ref.first_byte_ns && !request->ref.blocked &&
                   now - request->ref.last_progress_ns < rtt_ns * 3 / 2 &&
                   request->length - request->fetch_pos <= 2 * mp_curl_flight_bytes(&s->flight, now, rtt_ns);
        }
    }
    return due;
}

// A fresh connection may still be waiting for admission. Before the
// headers arrive, require a previous reply on this very connection.
static bool serving_http1(struct curl_handle_ref *ref)
{
    if (ref->first_byte_ns)
        return ref->http_version == 11;
    identify_connection(ref);
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *s = &ref->p->ctx->sockets[n];
        if (s->fd != CURL_SOCKET_BAD && s->connection_id && s->connection_id == ref->connection_id &&
            s->http_version == 11 && s->body_bytes && !elsewhere(ref->p, s))
            return true;
    }
    return false;
}

static const struct mp_curl_flight *flight_of(struct priv *p, const struct curl_handle_ref *ref)
{
#if HAVE_SOCKET_PROBES
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *s = &p->ctx->sockets[n];
        if (s->fd != CURL_SOCKET_BAD && s->connection_id && s->connection_id == ref->connection_id)
            return &s->flight;
    }
#endif
    return NULL;
}

// From the request to the first byte, without the time to connect.
static int64_t reply_time(const struct curl_handle_ref *ref)
{
    curl_off_t ready = 0;
    curl_easy_getinfo(ref->handle, CURLINFO_PRETRANSFER_TIME_T, &ready);
    return ref->first_byte_ns ? ref->first_byte_ns - ref->started_ns - ready * 1000 : 0;
}

// Give the first free lane to a missing prefix once other
// replies have beaten it by the time for another reply. Keep the original
// alive so a wrong prediction never discards work.
static bool rescue_head(struct priv *p, struct dynamic_request *spare,
                        struct range_desc *head, int64_t now, bool passed)
{
    struct dynamic_request *r = head->request;
    if (!r || !r->ref.pool || r->ref.blocked || p->ctx->playback_paused ||
        p->ctx->background_network || !serving_http1(&r->ref) ||
        p->lane_limit < p->opts->parallel_requests)
        return false;
    // On a long path a replacement has to pay for its own GET.
    // Compare body rates, without charging the original's handshake
    // to every remaining byte. Never race a nearly finished reply.
    double rtt = shortest_rtt_ms(p) / 1000;
    double age = MP_TIME_NS_TO_S(now - r->ref.started_ns);
    bool behind = head->overtaken_ns && MP_TIME_NS_TO_S(now - head->overtaken_ns) >= 1.5 * rtt;
    bool faster = false;
    if (p->range_grant) {
        // A new connection would be as late as this one. The next that gets
        // free comes sooner, and has shown what it carries.
        int64_t rtt_ns = MP_TIME_S_TO_NS(rtt);
        const struct mp_curl_flight *idle;
        next_flight(p, now, rtt_ns, 1, NULL, &idle);
        // A sender hears of a loss at the end of its reply only from its timer.
        // Do not wait for that when half a round trip more brought nothing.
        bool silent = mp_curl_reply_silent(now - r->ref.last_progress_ns, rtt_ns, reply_time(&r->ref));
        faster = r->ref.received && (silent || mp_curl_second_way(flight_of(p, &r->ref), now, rtt_ns,
                                                                  r->length - r->fetch_pos, idle));
        if (!idle || (r->ref.received && !faster))
            return false;
    }
    faster |= behind || (passed && age > 0 && (!p->range_grant || r->ref.received) &&
        faster_idle_connection(p, now, r->ref.received / age));
    if (!faster && p->served_ranges - r->served_at_start < MPMIN(2, p->selected_requests - 1))
        return false;
    double response = shorter(p->least_ttfb_ms, p->least_ttfb_before_ms);
    // The first interval is the original request's own response
    // time. On a fresh body allow for a delayed acknowledgement.
    double wait = 2 * MPMAX(1, MPMAX(shortest_rtt_ms(p), response));
    if (r->ref.first_byte_ns)
        wait = MPMAX(wait, 50);
    int64_t quiet = now - r->ref.last_progress_ns;
    if (!p->heavy_path && rtt > 0 && rtt < .25) {
        // A trickle keeps resetting the inactivity clock. Race a slow
        // first quarter only if the rest at this rate will outlast the film in hand.
        int64_t body = now - r->ref.first_byte_ns;
        bool trickle = faster && r->ref.first_byte_ns && r->fetch_pos < r->length / 4 &&
                       body >= MP_TIME_MS_TO_NS(wait) &&
                       (r->length - r->fetch_pos) * MP_TIME_NS_TO_S(body) >
                           r->ref.received * p->ctx->buffer_seconds;
        if (!trickle && !mp_curl_near_race(MP_TIME_NS_TO_S(quiet), wait / 1000,
                                           p->ctx->buffer_seconds))
            return false;
    } else if (!faster && quiet < MP_TIME_MS_TO_NS(wait)) {
        return false;
    }
    if (!race_head(p, spare, head))
        return false;
    if (head->start < p->restart_end)
        p->restart_rescued = true;
    return true;
}

static bool rescue_restart(struct priv *p, struct dynamic_request *spare, int64_t now)
{
    if (p->restart_rescued || !p->validator || p->retry.pending ||
        p->control_phase || (film_version(p) != 11 && !p->split_h2) ||
        p->recover_lane_ns || p->ctx->playback_paused || p->ctx->background_network ||
        p->lane_limit < p->opts->parallel_requests || p->selected_requests < 2)
        return false;
    int64_t rtt = MP_TIME_MS_TO_NS(MPMAX(1, shortest_rtt_ms(p)));
    uint64_t room = next_flight(p, now, rtt, 1, NULL, NULL);
    // A replacement has to wait for its own response. A server can
    // take longer to reply than the link takes to deliver a packet.
    double response = shorter(p->least_ttfb_ms, p->least_ttfb_before_ms);
    int64_t wait = MPMAX(rtt, MP_TIME_MS_TO_NS(response));
    struct range_desc *late = NULL;
    double worst = 0;
    mp_mutex_lock(&p->mtx);
    for (int i = 0; i < p->range_count; i++) {
        struct range_desc *range = &p->ranges[(p->range_head + i) % p->num_ranges];
        if (range->start >= p->restart_end)
            break;
        if (range->complete || !range->request || range->rescued || range->challenger ||
            range->retry_pending || !range->received)
            continue;
        struct curl_handle_ref *ref = &range->request->ref;
        uint64_t left = range->end - range->start - range->received;
        if (!left || left > range->received || left > room || ref->blocked)
            continue;
        if (now - ref->last_progress_ns < wait)
            continue;
        double finish = (double)left * (now - ref->first_byte_ns) / range->received;
        finish = MPMAX(finish, now - ref->last_progress_ns);
        if (finish > wait + rtt * ((double)left / room) && finish > worst) {
            late = range;
            worst = finish;
        }
    }
    mp_mutex_unlock(&p->mtx);
    if (!late || !start_range_transfer(spare, late))
        return false;
    late->rescued = true;
    p->restart_rescued = true;
    p->phase_raced = true;
    p->ctx->competing_requests++;
    return true;
}

// Whether the next request finds a connection that is open and has no work.
static bool connection_idle(struct priv *p, int64_t now)
{
    for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next) {
        if (!ref->connection_id)
            identify_connection(ref);
    }
    const struct mp_curl_flight *idle;
    next_flight(p, now, MP_TIME_MS_TO_NS(MPMAX(1, shortest_rtt_ms(p))), 1, NULL, &idle);
    return idle;
}

// What waits for a connection at work goes out on the first that gets free.
// After one and a half round trips a new one would have been as good.
static bool hold_ends(struct priv *p, int64_t since, int64_t now)
{
    if (connection_idle(p, now))
        return true;
    // Most of them are open, so the next gets free before a new one could serve.
    bool soon = open_connections(p) >= MPMAX(1, p->selected_requests / 2);
    return now - since >= MP_TIME_MS_TO_NS((soon ? 3 : 1.5) * shortest_rtt_ms(p)) ||
           (!soon && !warm_requests(p));
}

// Cut a piece off the start of a range nobody has asked for yet. Pointers to
// other ranges do not survive this.
static struct range_desc *split_range(struct priv *p, struct range_desc *range, uint64_t bytes)
{
    uint64_t size = range->end - range->start;
    struct mp_curl_range piece = {0}, rest = {0};
    if (bytes >= size || !mp_curl_range_init(&piece, bytes))
        return range;
    bool split = mp_curl_range_init(&rest, size - bytes);
    mp_mutex_lock(&p->mtx);
    while (p->copying && p->range_count == p->num_ranges) {
        p->copy_waiter = true;
        mp_cond_wait(&p->cond, &p->mtx);
    }
    p->copy_waiter = false;
    int at = (range - p->ranges + p->num_ranges - p->range_head) % p->num_ranges;
    // Without room here one connection would get the whole front.
    if (split && p->range_count == p->num_ranges)
        grow_ranges(p);
    range = &p->ranges[(p->range_head + at) % p->num_ranges];
    if (!split || p->range_count == p->num_ranges) {
        mp_mutex_unlock(&p->mtx);
        mp_curl_range_release(&piece, piece.size);
        mp_curl_range_release(&rest, rest.size);
        return range;
    }
    release_range(p, &p->ranges[(p->range_head + p->range_count) % p->num_ranges]);
    for (int n = p->range_count++; n > at; n--) {
        struct range_desc *to = &p->ranges[(p->range_head + n) % p->num_ranges];
        struct range_desc *from = &p->ranges[(p->range_head + n - 1) % p->num_ranges];
        *to = *from;
        if (to->request)
            to->request->range = to;
        if (to->challenger)
            to->challenger->range = to;
    }
    struct range_desc *behind = &p->ranges[(p->range_head + at + 1) % p->num_ranges];
    mp_curl_range_release(&range->data, size);
    range->data = piece;
    behind->data = rest;
    range->end = behind->start = range->start + bytes;
    mp_mutex_unlock(&p->mtx);
    return range;
}

// The next piece of the front after a jump, for a connection that got free.
static struct range_desc *held_range(struct priv *p, int64_t now, bool *holding)
{
    struct range_desc *range = NULL;
    mp_mutex_lock(&p->mtx);
    for (int n = 0; n < p->range_count && !range; n++) {
        struct range_desc *next = &p->ranges[(p->range_head + n) % p->num_ranges];
        if (next->held_ns && !next->request)
            range = next;
    }
    mp_mutex_unlock(&p->mtx);
    *holding = range;
    if (!range || !hold_ends(p, range->held_ns, now))
        return NULL;
    // What it carries at once. The picture waits for the last of these pieces.
    uint64_t flight = next_flight(p, now, MP_TIME_MS_TO_NS(MPMAX(1, shortest_rtt_ms(p))), 1, NULL, NULL);
    uint64_t bytes = (flight + 65535) / 65536 * 65536;
    return split_range(p, range, MPCLAMP(bytes, 64 << 10, p->opts->max_request_size));
}

// The late piece that starts here, unless it got its second try meanwhile.
static struct range_desc *late_range(struct priv *p, uint64_t start)
{
    struct range_desc *late = NULL;
    mp_mutex_lock(&p->mtx);
    for (int n = 0; n < p->range_count && !late; n++) {
        struct range_desc *range = &p->ranges[(p->range_head + n) % p->num_ranges];
        if (range->start == start && range->request && !range->complete && !range->rescued && !range->challenger)
            late = range;
    }
    mp_mutex_unlock(&p->mtx);
    return late;
}

// A new connection needs three round trips for its first bytes. Leave the
// front after a jump to those that only have to finish an old reply, and let
// the new ones start behind it.
static void hold_front(struct priv *p, int64_t now)
{
    int64_t rtt = MP_TIME_MS_TO_NS(MPMAX(1, shortest_rtt_ms(p)));
    uint64_t sum = 0;
    for (struct warm_request *w = p->ctx->warm; w; w = w->next) {
        if (w->ref.p == p && !w->opening && w->ref.pool == p->pool)
            sum += mp_curl_flight_best(flight_of(p, &w->ref), now, rtt);
    }
    // One piece for each. What is left over would wait behind the next ones.
    uint64_t end = MPMIN(p->restart_end, p->next_schedule + sum);
    struct range_desc *range = end > p->next_schedule
        ? queue_next_range(p, end - p->next_schedule) : NULL;
    if (range)
        range->held_ns = now;
}

// Before the demuxer knows the film's rate, give one connection a second
// per piece. Measure just this body, so a small header or index that took
// a while to arrive does not prejudice the next request.
static bool slow_opening_body(const struct priv *p, int64_t now)
{
    for (int n = -1; n < p->num_requests; n++) {
        const struct dynamic_request *r = n < 0 ? NULL : &p->requests[n];
        const struct curl_handle_ref *ref = r ? &r->ref : &p->primary_ref;
        if (!ref->pool || !ref->first_byte_ns || ref->blocked || (r && !r->range))
            continue;
        int64_t age = now - ref->first_byte_ns;
        uint64_t size = r ? ref->received + (r->length - r->fetch_pos)
                          : p->primary_end - p->request_start;
        return age >= MP_TIME_MS_TO_NS(250) && ref->received < size &&
               ref->received < MP_TIME_NS_TO_S(age) * size;
    }
    return false;
}

static void fill_dynamic(struct priv *p)
{
    if (p->leaving)
        return;
    // Several replies can end at once. Until all are handled curl has more
    // idle connections than is known here, and takes another than expected.
    if (p->ctx->in_completions && p->heavy_path) {
        p->next_service_ns = 0;
        return;
    }
    if (p->lane_limit < p->opts->parallel_requests)
        clear_warm_requests(p, 0);
    else
        clear_warm_requests(p, mp_time_ns());
    if (p->held_primary_ns && hold_ends(p, p->held_primary_ns, mp_time_ns())) {
        start_request(p);
        p->primary_ref.http_version = 11;
    }
    for (int n = 0; n < p->num_requests; n++) {
        struct dynamic_request *request = &p->requests[n];
        if (request->ref.pool && !request->range &&
            !(p->heavy_path && retain_warm_request(request)))
            cut_transfer(&request->ref);
    }
    mp_mutex_lock(&p->mtx);
    if (p->range_count)
        release_range(p, &p->ranges[p->range_head]);
    for (int n = p->range_count; n < p->num_ranges; n++)
        release_range(p, &p->ranges[(p->range_head + n) % p->num_ranges]);
    mp_mutex_unlock(&p->mtx);
    if (p->retry.resume_ns || p->stream_error || atomic_load(&p->aborted))
        return;
    int64_t now = mp_time_ns();
    if (p->pool_transition) {
        if (p->learning_active)
            return;
        p->pool_transition = false;
        p->udp_limited = false;
        select_stream_pool(p);
        if (p->building_reserve && p->auto_prefer_h1)
            p->startup = true;
        // A new pool ends any trial, but evidence stays: what no longer
        // matches the socket shape is already ignored by its profile.
        end_control_phase(p);
        struct mp_curl_controller fresh = {0};
        memcpy(fresh.counts, p->controller.counts, sizeof(fresh.counts));
        p->controller = fresh;
        reset_phase(p, now);
        if (p->http_limit == 11) {
            // Neither the stream count nor the wait on a broken HTTP/2
            // connection belongs to the first batch of HTTP/1.1 sockets.
            if (!p->opts->fixed_requests) {
                p->selected_requests = 1;
                p->startup = true;
                p->startup_ns = now;
            }
            begin_http1(p, now);
        }
    }
    // Unlike an explicit HTTP refusal, a few lost connections can
    // belong to a transient interruption on the previous path.
    if (p->close_limit_ns && now >= p->close_limit_ns && !p->retry.pending && !p->control_phase) {
        p->close_limit_ns = p->recover_lane_ns = 0;
        p->lane_limit = p->opts->parallel_requests;
        p->selected_requests = MPCLAMP(p->recover_requests, 1, p->lane_limit);
        follow_origin_limit(p, now);
        if (p->ctx->stream_id == p->stream_id)
            p->ctx->selected_requests = p->selected_requests;
    }
    // With a piece that nobody fetches yet, never a second copy of one. A
    // refusal costs some round trips and that piece once more, which the film
    // must have in hand. One that never gets there needs the others most.
    bool busy_try = p->busy && p->lane_limit == p->busy_lanes && !p->startup &&
                    p->next_schedule < dynamic_limit(p) &&
                    (p->ctx->buffer_seconds >= 1 + 6 * shortest_rtt_ms(p) / 1000 ||
                     now - p->recover_lane_ns >= MP_TIME_S_TO_NS(5));
    if (p->lane_limit < p->opts->parallel_requests && now >= p->recover_lane_ns &&
        !p->retry.pending && !p->ctx->playback_paused &&
        (p->ctx->buffer_seconds >= 8 || busy_try))
    {
        p->lane_limit++;
        p->probe_wait_ns = mp_curl_probe_wait(p->probe_wait_ns, false, p->probe_held);
        p->lane_probed = true;
        p->probe_held = false;
        // Spares and a second request after a jump are allowed again at 0.
        p->recover_lane_ns = p->lane_limit < p->opts->parallel_requests
            ? now + p->probe_wait_ns : 0;
        origin_connections(p, 0, now);
        if (p->selected_requests == p->lane_limit - 1 &&
            p->selected_requests < p->recover_requests)
        {
            p->selected_requests++;
            if (p->ctx->stream_id == p->stream_id)
                p->ctx->selected_requests = p->selected_requests;
            p->phase_invalid = true;
        }
    }
    // Even a server that answers immediately can limit each connection.
    // If one falls short, let the ordinary startup controller choose how
    // many to use. A seek on the same stream must not retry the same limit.
    // The opening 256 KiB includes TCP slow start. Give the body a
    // quarter second and leave a single socket alone if it builds reserve.
    int64_t age = now - p->primary_ref.first_byte_ns;
    bool unknown = !p->played && p->ctx->media_bitrate <= 0;
    if (p->nearby && p->lane_limit > 1 && !p->ctx->playback_paused &&
        !p->ctx->background_network && !p->ctx->configured.app_hidden &&
        atomic_load_explicit(&p->ctx->active_streams, memory_order_relaxed) == 1 &&
        ((p->played && p->ctx->playback_state.paused_for_cache) ||
         (unknown && slow_opening_body(p, now)) ||
         (age >= MP_TIME_MS_TO_NS(250) && age <= MP_TIME_S_TO_NS(1) &&
          p->ctx->buffer_seconds < .25 && p->body_rate > 0 &&
          p->body_rate < 1.3 * p->ctx->media_bitrate / 8)))
    {
        // Size the first batch from the measured lane. If the whole
        // line is slow, opening eight sockets at once only adds load.
        // With no demand estimate, let the ordinary startup ramp run.
        p->nearby_requests = unknown ? p->lane_limit :
            MPMAX(2, mp_curl_connection_count(p->lane_limit, p->ctx->media_bitrate,
                                             shortest_rtt_ms(p), p->ttfb_ms, 0, p->body_rate));
        p->startup = true;
        p->startup_ns = now;
    }
    if (p->startup) {
        // The controller follows the film only once the start is over.
        if (p->startup_ordered != p->total_ordered) {
            p->startup_ordered = p->total_ordered;
            p->startup_progress_ns = now;
        }
        int64_t progress_ns = MPMAX(p->startup_ns, p->startup_progress_ns);
        double tcp_rtt_ms = -1;
        uint64_t rcv_wnd = 0;
        inspect_tcp_sockets(p, &tcp_rtt_ms, &rcv_wnd, NULL);
        double measured_rtt_ms = mp_curl_path_rtt_ms(shortest_rtt_ms(p), tcp_rtt_ms, 0);
        double eff_rtt_ms = mp_curl_path_rtt_ms(measured_rtt_ms, 0, p->ttfb_ms);
        const struct curl_handle_ref *probe = &p->primary_ref;
        int64_t wait = probe->first_byte_ns - probe->started_ns;
        int64_t body = probe->last_progress_ns - probe->first_byte_ns;
        // Overlap only after a useful response whose wait exceeded its
        // payload time. H2 can do this on the already established socket.
        bool overlap = p->main_playback && p->primary_done && probe->http_version == 20 && !probe->blocked &&
                       measured_rtt_ms > 0 && measured_rtt_ms < 35 && wait > 0 &&
                       body >= 0 && body < wait && probe->received &&
                       probe->received >= p->ctx->media_bitrate / 8.0 * MP_TIME_NS_TO_S(body);
        struct mp_curl_startup_input sin = {
            .max_requests = p->lane_limit,
            .fixed_requests = p->opts->fixed_requests,
            .previous_requests = p->selected_requests,
            .secondary = !p->main_playback,
            .independent = film_version(p) == 11 || p->split_h2,
            .demand_bps = p->ctx->media_bitrate,
            .rtt_ms = measured_rtt_ms,
            .ttfb_ms = p->ttfb_ms,
            .response_ms = p->answers >= 2 || p->least_ttfb_before_ms > 0
                ? shorter(p->least_ttfb_ms, p->least_ttfb_before_ms) : 0,
            .receive_window_bytes = initial_window(p, rcv_wnd),
            .multiplex_range_bytes = overlap ? probe->received : 0,
            .now_ns = now,
            .startup_age_ns = now - p->startup_ns,
            .prefix_wait_ns = now - progress_ns,
            .seeking = p->ctx->playback_seeking,
        };
        // A burst from eight idle sockets can overflow a nearby TV's
        // adapter even when a single socket easily carries the film.
        // A short TCP path can still pay a long wait on every range.
        // Allow two answers so a cold connection alone cannot rule it out.
        bool nearby = !sin.secondary && !sin.fixed_requests && sin.independent &&
            measured_rtt_ms > 0 && measured_rtt_ms <= 10 &&
            sin.response_ms <= 20;
        if (nearby && p->nearby_requests)
            sin.max_requests = MPMIN(sin.max_requests, p->nearby_requests);
        p->nearby = nearby && !p->nearby_requests;
        p->selected_requests = p->nearby ? 1 : mp_curl_controller_startup_requests(&p->controller, &sin);
        if (overlap && p->next_schedule == p->primary_end && p->selected_requests > 1 &&
            !p->controller.preferred && p->ctx->media_bitrate > 0)
            p->segment_size = MPMAX(p->segment_size, initial_range_size(p, 1));
        p->urgency = 1;
        if (p->ctx->stream_id == p->stream_id)
            p->ctx->selected_requests = p->selected_requests;
        int64_t max_startup_ns = MPCLAMP(MP_TIME_MS_TO_NS(6 * MPMAX(50.0, eff_rtt_ms)),
                                         MP_TIME_S_TO_NS(1), MP_TIME_S_TO_NS(2));
        if (p->ctx->buffer_seconds >= .5 || now - p->startup_ns >= max_startup_ns) {
            // A fixed request count never refills. Use the ordered
            // opening second before the first ordinary phase replaces
            // the demand and rate that applied while the reader waited.
            struct curl_ctx *ctx = p->ctx;
            if (!p->http_mode && !p->auto_prefer_h1 && !p->split_h2 &&
                probe->http_version == 20 && p->selected_requests > 1 &&
                ctx->stream_id == p->stream_id && !ctx->capacity_samples &&
                now - p->startup_ns >= MP_TIME_S_TO_NS(1) &&
                ctx->buffer_seconds < .5 && ctx->media_bitrate > 0 &&
                !ctx->background_network && !ctx->playback_paused && !ctx->playback_seeking &&
                !p->phase_blocked && !p->phase_invalid && !p->phase_raced && !probe->blocked && p->learning_active)
            {
                uint64_t ordered = probe->received + (p->ordered_pos - p->primary_end);
                if (ordered) {
                    ctx->capacity = ordered / MP_TIME_NS_TO_S(now - p->startup_ns);
                    ctx->capacity_samples = ++p->capacity_samples;
                }
            }
            p->startup = false;
            reset_phase(p, now);
        }
    }
    evaluate_auto_transport(p, now, false);
    if (!p->startup)
        update_adaptation(p);
    size_ranges(p);
    if (!p->refill_rate)
        p->refill_ns = 0;
    // Keep ALPN and the primary's warm connection for short files. For a
    // long transfer with at least two batches left, parallel HTTP/2 sockets
    // can amortize setup and grow independent congestion and receive windows.
    if (p->http_mode == 1 && !p->split_h2 && !p->http_limit && !p->control_phase &&
        p->primary_ref.http_version == 20 && p->connect_rtt_ms >= 100 &&
        p->selected_requests > 1 && p->next_schedule == p->primary_end &&
        dynamic_limit(p) - p->next_schedule >= 2ULL * p->segment_size * p->selected_requests &&
        origin_count(p, 0, now) != 1)
    {
        p->split_h2 = true;
        if (!select_stream_pool(p))
            p->split_h2 = false;
    }
    // Drain a configuration generation before beginning the next trial.
    // Otherwise a new request can contribute only half its time/body.
    if (p->transitioning || p->pool_transition)
        return;
    mp_mutex_lock(&p->mtx);
    bool head_read = p->ordered_pos >= p->scrub_end && p->ordered_pos == p->queue_pos;
    mp_mutex_unlock(&p->mtx);
    if (p->resuming && p->scrub_end && head_read) {
        // The reader needs more of it. Take twice as much each time.
        p->restart_end = p->scrub_end = p->scrub_end + (p->scrub_end - p->request_start);
        p->resuming = p->scrub_end - p->request_start < 8 << 20;
    }
    bool scrubbing = p->scrub_end &&
        (p->resuming || now - p->last_jump_ns < MP_TIME_MS_TO_NS(750)) &&
        !p->retry.pending && !p->control_phase;
    int lanes = scrubbing ? MPMIN(4, p->selected_requests) : p->selected_requests;
    // A first reply still arriving on the HTTP/2 connection left behind is
    // none of the separate ones. Waiting for it gives the piece at the front
    // to a connection opened last, behind pieces that nobody waits for yet.
    bool full = p->opts->fixed_requests || p->selected_requests >= p->lane_limit;
    bool probe = p->primary_ref.pool && (p->primary_ref.pool == p->pool || full);
    int scheduled = probe;
    // The few requests of a quick series of skips are for the last of them.
    // They must not wait until the replies to those before it are drained.
    scheduled += scrubbing ? 0 : warm_requests(p);
    // The first step is the header and one more piece. Send that piece
    // even if the HEADs are still pending, and keep room for the index
    // even if they all completed before the header.
    if (p->opening_without_rate && p->primary_ref.pool && !p->served_ranges &&
        p->ctx->media_bitrate <= 0 && lanes == 2 && !full)
        scheduled = 1;
    scheduled += tail_running(p);
    for (int n = 0; n < p->num_requests; n++) {
        struct dynamic_request *request = &p->requests[n];
        if (request->ref.pool && request->ref.generation != p->generation)
            return;
        scheduled += request->ref.pool != NULL;
    }
    // Storage, not ring space, bounds read-ahead: a range holds its bytes
    // until they are read, so later ranges never overtake the queue's budget.
    // While the consumer still has a range of unread bytes, wait for room to
    // refill a whole batch. Trickling one range per consumed range would
    // measure one transfer while reporting the selected count.
    mp_mutex_lock(&p->mtx);
    if (!p->retry.pending && p->num_ranges - p->range_count < p->selected_requests - scheduled &&
        p->ordered_pos == p->queue_pos &&
        mp_curl_budget_raw_available(&p->ctx->budget) > MPMIN(1 << 20, p->ctx->budget.baseline / 4))
        grow_ranges(p);
    int room = p->num_ranges - p->range_count;
    uint64_t unread = p->ordered_pos - p->queue_pos;
    bool wait_for_head = false;
    const struct mp_curl_playback_state *state = &p->ctx->playback_state;
    bool opening = !p->seek_pending && (!state->restart_complete || state->paused_for_cache);
    uint64_t holes[4]; // where they start, as a split moves them
    int missing = 0;
    bool passed = false;
    if (scheduled && !p->retry.pending && !p->control_phase) {
        // The probe is the first lane of the opening batch. Protect the
        // first missing range, then let free lanes build the reserve
        // before the player restarts.
        uint64_t batch = p->segment_size * (p->selected_requests - 1);
        wait_for_head = opening && p->next_schedule - p->primary_end >= batch &&
                        p->ordered_pos - p->primary_end < MPMIN(batch, p->segment_size);
        // Keep filling behind the first missing piece. An overtaken
        // connection can keep trickling for seconds, long after the
        // middle of its batch has finished. Race at most four gaps.
        if (p->range_count && film_version(p) == 11 && stream_reorder(p) > 0) {
            int limit = p->range_grant && lanes >= 8 ? MP_ARRAY_SIZE(holes) : 1;
            int gaps = 0;
            for (int i = 0; i < p->range_count; i++) {
                struct range_desc *head = &p->ranges[(p->range_head + i) % p->num_ranges];
                if (head->complete) {
                    if (missing)
                        passed = true;
                    continue;
                }
                if (++gaps > limit)
                    break;
                struct dynamic_request *r = head->request;
                if (!r || head->rescued || head->challenger || (!p->validator && head->received))
                    continue;
                if (p->range_grant && !head->overtaken_ns &&
                    p->served_ranges - r->served_at_start >= lanes / 2)
                    head->overtaken_ns = now;
                if (!unread || p->range_grant)
                    holes[missing++] = head->start;
            }
        }
    }
    // Without a validator a piece plays only once it is complete. Near by ask
    // for half a second of film in a piece, and for three of them at once.
    // More keeps the first one waiting on a slow line, and hides what arrives
    // before a stall. The pieces of a dense film are smaller than that.
    uint64_t light = 0, on_the_way = 0;
    double rtt_ms = shortest_rtt_ms(p);
    if (!p->validator && p->main_playback && !p->opts->fixed_requests && !p->control_phase &&
        film_version(p) == 11 && rtt_ms > 0 && rtt_ms <= 10 && p->ctx->media_bitrate > 0)
    {
        // Where every answer takes long, a piece has to last until the next.
        double wait = 1.25 * shorter(p->least_ttfb_ms, p->least_ttfb_before_ms) / 1000;
        light = MPMAX(p->ctx->media_bitrate / 8 * MPCLAMP(wait, .5, 1), 64 << 10);
        if (!p->primary_done)
            on_the_way = p->primary_end - p->request_start - p->request_received;
        for (int n = 0; n < p->range_count; n++) {
            const struct range_desc *range = &p->ranges[(p->range_head + n) % p->num_ranges];
            if (!range->complete)
                on_the_way += range->end - range->start;
        }
    }
    mp_mutex_unlock(&p->mtx);

    // Avoid filling the old ring while its replacement needs the link.
    // Finish outstanding ranges and still service actual reader demand.
    if (unread && atomic_load(&p->global->hold_readahead))
        return;
    int wanted = lanes - scheduled;
    if (!missing && !p->range_grant && !p->retry.pending && wanted > 0 && room < wanted && unread >= p->segment_size) {
        begin_ring_wait(p, mp_time_ns());
        return;
    }
    if (p->hold_front && !p->retry.pending)
        hold_front(p, now);
    p->hold_front = false;
    for (int n = 0; n < p->num_requests && scheduled < lanes; n++) {
        struct dynamic_request *request = &p->requests[n];
        if (((probe || p->held_primary_ns) && n == 0) || request->ref.pool)
            continue;
        bool holding = false;
        struct range_desc *held = held_range(p, now, &holding);
        if (held) {
            held->held_ns = 0;
            request->ref.fresh_connection = false;
            if (!start_range_transfer(request, held))
                break;
            scheduled++;
            continue;
        }
        for (int i = 0; i < missing && !request->ref.pool; i++) {
            struct range_desc *late = late_range(p, holes[i]);
            if (late)
                rescue_head(p, request, late, now, passed);
        }
        if (request->ref.pool) {
            scheduled++;
            continue;
        }
        if (p->restart_end && rescue_restart(p, request, now)) {
            scheduled++;
            continue;
        }
        if (scrubbing && holding)
            break;
        // Beyond the decoder prefix allow the reader to keep going
        // one range at a time, without queuing a speculative batch.
        if (scrubbing && p->next_schedule >= p->scrub_end && (scheduled || unread))
            break;
        if (!p->range_grant && (wait_for_head || (missing && scheduled + 1 == lanes)))
            break;
        if (p->restart_end && wait_for_reuse(p, scheduled, now))
            break;
        // At the connection limit the first HTTP/2 reply can leave slot
        // zero without a socket in the new pool. The short first pieces
        // may still be in flight, too early for connection_due to see.
        bool left_h2 = n == 0 && p->primary_done && p->primary_ref.http_version == 20 &&
                       (p->auto_prefer_h1 || p->split_h2) && p->served_ranges == 1;
        if (full && scheduled && opening && p->main_playback && !p->retry.pending &&
            !p->control_phase && (left_h2 || (!p->range_grant && film_version(p) == 11)))
        {
            // Let the next connection that gets free take the front.
            request->ref.fresh_connection = false;
            if (left_h2 || connection_due(p, now)) {
                // A trickle stays due for ever. Hold no piece for longer
                // than one and a half round trips.
                if (p->held_offset != p->next_schedule) {
                    p->held_offset = p->next_schedule;
                    p->held_ns = now;
                }
                if (now - p->held_ns < MP_TIME_MS_TO_NS(1.5 * shortest_rtt_ms(p)))
                    break;
            }
        }
        uint64_t bytes = p->segment_size;
        if (light) {
            bytes = MPMIN(bytes, light);
            if (on_the_way && on_the_way + bytes > 3 * light && !p->retry.pending)
                break;
        } else if (!p->validator && p->nearby) {
            bytes = MPMIN(bytes, 256 << 10);
        }
        if (p->range_grant && p->next_schedule - p->primary_end < (uint64_t)lanes * (1 << 20))
            bytes = MPMIN(bytes, 1 << 20);
        // A late piece on a new connection stays late, and its race closes one
        // more connection. Ask for what this one can bring in time.
        bool fresh = false;
        uint64_t whole = bytes;
        // Bursts from a large pool can make the sender leave slow start
        // early. Start the front immediately and spread the first group
        // over one round trip. A jump gets a fresh schedule.
        bool spread = p->main_playback && !scrubbing && !p->retry.pending &&
                      !p->played && film_version(p) == 11 &&
                      lanes >= 14 && p->spread_sent < lanes && shortest_rtt_ms(p) > 0;
        if (spread && now < p->spread_next_ns)
            break;
        if (p->refill_rate && p->refill_ns > now)
            break;
        if (p->range_grant && !p->retry.pending && !p->refill_rate) {
            int64_t rtt = MP_TIME_MS_TO_NS(MPMAX(1, shortest_rtt_ms(p)));
            fresh = scheduled + 1 == p->selected_requests && open_spare(p, now);
            const struct mp_curl_flight *idle;
            uint64_t flight = next_flight(p, now, rtt, 1, NULL, &idle);
            // How long the film takes to get there, in round trips.
            double due = (p->next_schedule - p->ordered_pos) * 8.0 / MPMAX(1, p->ctx->media_bitrate) +
                         p->ctx->buffer_seconds;
            // After a jump some connections are missing. A new one takes three
            // round trips to its first bytes and up to three more for a small
            // piece. Give it film behind the front, and keep that for those
            // that are open.
            double reach = 6 * MP_TIME_NS_TO_S(rtt);
            if (p->jumped_ns && now - p->jumped_ns < 3 * rtt && !idle && !fresh &&
                due < reach && open_connections(p))
            {
                struct range_desc *front =
                    queue_next_range(p, (reach - due) * p->ctx->media_bitrate / 8 + 1);
                if (!front)
                    break;
                front->held_ns = now;
                due = reach;
            }
            // Until the film moves again it is not read, and near a peak all
            // of this has to be there first.
            if (p->jumped_ns && opening)
                due = MPMIN(due, 2 * MP_TIME_NS_TO_S(rtt));
            bytes = MPMIN(mp_curl_window_piece(bytes, fresh ? 0 : flight, due / MP_TIME_NS_TO_S(rtt)),
                          (uint64_t)p->opts->max_request_size);
            // One that gets free in the meantime can take the piece meant for
            // a wide one. The film must not wait for that after a jump.
            if (p->jumped_ns && !p->played)
                bytes = MPMIN(bytes, MPMAX(4 * middle_flight(p, now, rtt), 256 << 10));
        }
        bool restart = p->restart_end && !p->retry.pending && !p->control_phase &&
                       (p->primary_ref.http_version == 11 || p->primary_ref.http_version == 20);
        if (restart && p->selected_requests > 1 && p->next_schedule < p->restart_end) {
            int64_t rtt = MP_TIME_MS_TO_NS(MPMAX(1, shortest_rtt_ms(p)));
            uint64_t sum;
            uint64_t flight = next_flight(p, now, rtt, lanes - scheduled, &sum, NULL);
            // One large piece on a new connection would keep the picture waiting
            // alone. This happens before the number for this film is known.
            if (p->range_grant && flight <= mp_curl_flight_bytes(NULL, now, rtt))
                whole = MPMIN(whole, 384 << 10);
            bytes = mp_curl_restart_piece(whole, p->restart_end - p->next_schedule,
                                          flight, sum, lanes - scheduled);
        } else if (p->seek_pending && !p->retry.pending && !p->control_phase &&
                   (film_version(p) == 11 || p->split_h2))
        {
            uint64_t outstanding = p->next_schedule - p->ordered_pos;
            if (!p->primary_done)
                outstanding += p->primary_end - p->request_start - p->request_received;
            uint64_t target = p->restart_end > p->primary_end ? p->restart_end - p->primary_end : 0;
            uint64_t progress = p->ordered_pos - p->primary_end;
            uint64_t prefix = mp_curl_seek_batch(bytes, p->next_schedule - p->primary_end,
                                                 p->selected_requests, target + progress);
            // A rate measured under a one-RTT limit can keep lowering
            // that limit. Only bound speculation for unknown media,
            // and only until the first picture.
            if (prefix) {
                bytes = prefix;
            } else if (!p->restart_end && !p->ctx->playback_state.restart_complete) {
                bytes = mp_curl_seek_range(bytes, outstanding, p->ctx->capacity, shortest_rtt_ms(p));
                if (!bytes)
                    break;
            }
        }
        // The idle probe socket can be the first one curl reuses.
        // Give it a short head before the rest of the next batch.
        if (!p->seek_pending && !p->control_phase &&
            p->selected_requests > 1 && film_version(p) == 11 &&
            p->next_schedule - p->primary_end == bytes * (p->selected_requests - 1))
            bytes = MPMIN(bytes, 256 << 10);
        if (scrubbing && p->next_schedule >= p->scrub_end)
            bytes = MPMIN(bytes, 256 << 10);
        struct range_desc *range = queue_next_range(p, bytes);
        if (!range) {
            if (!p->retry.pending && p->next_schedule < dynamic_limit(p))
                begin_ring_wait(p, mp_time_ns());
            break;
        }
        end_ring_wait(p);
        on_the_way += range->end - range->start;
        if (fresh || (!p->range_grant && scheduled + 1 == p->selected_requests && open_spare(p, now)))
            request->ref.fresh_connection = true;
        if (!start_range_transfer(request, range))
            break;
        scheduled++;
        if (spread) {
            if (!p->spread_sent)
                p->spread_start_ns = now;
            p->spread_sent++;
            p->spread_next_ns = p->spread_start_ns +
                MP_TIME_MS_TO_NS(shortest_rtt_ms(p)) * p->spread_sent / lanes;
            if (p->spread_sent < lanes)
                break;
        }
        if (p->refill_rate) {
            p->refill_ns = now + MP_TIME_S_TO_NS((range->end - range->start) / p->refill_rate);
            break;
        }
    }
}

static size_t discard_warm_bytes(char *data, size_t size, size_t count, void *opaque)
{
    return size * count;
}

// A connection that reads an old reply to the end grows on it.
static size_t drain_warm_bytes(char *data, size_t size, size_t count, void *opaque)
{
    struct warm_request *warm = opaque;
    int64_t now = mp_time_ns();
    record_flight(&warm->ref, now, size * count);
    warm->until_ns = MPCLAMP(now + warm->rtt_ns * 3 / 2, warm->until_ns, warm->latest_ns);
    warm->left -= MPMIN(warm->left, size * count);
    return size * count;
}

// Ends those that have had their time, or with 0 all.
static void clear_warm_requests(struct priv *p, int64_t now)
{
    struct warm_request **link = &p->ctx->warm;
    while (*link) {
        struct warm_request *warm = *link;
        if (warm->ref.p != p || (now && now < warm->until_ns)) {
            link = &warm->next;
            continue;
        }
        *link = warm->next;
        cut_transfer(&warm->ref);
        curl_easy_cleanup(warm->ref.handle);
        curl_slist_free_all(warm->headers);
        talloc_free(warm);
    }
}

// A speculative HEAD is not evidence of how many film requests will
// succeed. A refusal does rule out warming that origin again.
static bool opening_refused(struct priv *p, bool remember)
{
    bool refused = false;
    mp_mutex_lock(&origin_lock);
    for (int i = 0; i < MP_ARRAY_SIZE(origins); i++) {
        struct origin_state *origin = &origins[i];
        if (!strcmp(origin->key, p->origin)) {
            origin->refused_opening |= remember;
            refused = origin->refused_opening || (origin->connections &&
                (!origin->close_limit_ns || mp_time_ns() < origin->close_limit_ns));
            break;
        }
    }
    mp_mutex_unlock(&origin_lock);
    return refused;
}

// The primary GET is already in the multi. CONNECT_ONLY sockets cannot
// serve another transfer, so use the same unauthenticated root HEAD as
// the details page, in the film's pool. Never send media headers here.
static void warm_opening(struct priv *p)
{
    struct curl_ctx *ctx = p->ctx;
    const struct mp_curl_control *control = &ctx->configured;
    if (p->opening_planned || !p->primary_ref.pool || p->primary_response_ns ||
        p->probed || p->request_start || p->nested || !p->main_playback ||
        !p->startup || !p->origin[0] || !spare_connections(p) || p->seek_pending ||
        p->retry.pending || p->retry.resume_ns || p->http_mode == 1 || p->http_mode == 3 ||
        ctx->background_network || control->app_hidden || control->suspend_retries ||
        atomic_load_explicit(&ctx->active_streams, memory_order_relaxed) != 1 ||
        find_preconnect(ctx, p->origin) || opening_refused(p, false))
        return;
    double rtt = 0;
    int64_t newest = 0;
    int64_t wall = (int64_t)time(NULL) * 1000;
    double demand = ctx->media_bitrate;
    if (matches_primary_origin(p)) {
        for (int n = 0; n < control->num_samples; n++) {
            const struct mp_curl_sample *sample = &control->samples[n];
            if (sample->source == 2 && sample->path_rtt_ms > 0 && sample->http_version == 11 &&
                sample->updated_ms > newest && sample->updated_ms <= wall + 5000 &&
                wall - sample->updated_ms <= INT64_C(604800000))
            {
                newest = sample->updated_ms;
                rtt = sample->path_rtt_ms;
            }
        }
    }
    if (!strcmp(p->origin, ctx->preconnect_origin) && ctx->preconnect_rtt_ms > 0)
        rtt = ctx->preconnect_rtt_ms;
    curl_off_t connected = 0, resolved = 0;
    long redirects = 0;
    curl_easy_getinfo(p->curl, CURLINFO_REDIRECT_COUNT, &redirects);
    if (redirects)
        return;
    if (curl_easy_getinfo(p->curl, CURLINFO_CONNECT_TIME_T, &connected) == CURLE_OK &&
        curl_easy_getinfo(p->curl, CURLINFO_NAMELOOKUP_TIME_T, &resolved) == CURLE_OK &&
        connected > resolved)
        rtt = (connected - resolved) / 1000.;
#if HAVE_SOCKET_PROBES
    // curl tells only after the TLS handshake.
    for (int n = 0; rtt <= 0 && n < MP_CURL_MAX_SOCKETS; n++) {
        struct curl_socket_info *socket = &ctx->sockets[n];
        if (socket->fd != CURL_SOCKET_BAD && socket->tcp && !elsewhere(p, socket))
            record_link(ctx, socket, mp_time_ns(), MP_CURL_AWAITING_HEADERS);
    }
    if (rtt <= 0)
        rtt = shortest_rtt_ms(p);
#endif
    if (rtt <= 0)
        return;
    p->opening_planned = true;
    // Without a rate the first answer still needs the next piece and the
    // file index. Prepare only the initial step of the ordinary ladder.
    p->opening_without_rate = demand <= 0 && control->direct_file && rtt >= 250 &&
                              !p->opts->fixed_requests;
    if (!p->opening_without_rate && (rtt < 100 || demand / 8 * rtt / 1000 < (1 << 20)))
        return;
    struct mp_curl_startup_input input = {
        .max_requests = p->lane_limit,
        .fixed_requests = p->opts->fixed_requests,
        .independent = true, .demand_bps = demand, .rtt_ms = rtt,
    };
    int count = mp_curl_controller_startup_requests(NULL, &input);
    count = MPMIN(count, 1 + spare_connections(p));
    // The loan for the first batch has to be there with the first answer.
    struct mp_curl_range_plan plan = mp_curl_playback_range(demand / 8, rtt / 1000, count,
                                                            p->opts->max_request_size, 0);
    p->range_grant = 8 * plan.batch;
    p->heavy_path = plan.batch;
    // So far away and at this rate automatic would leave HTTP/2 with the first
    // answer. Open these connections where the film will look for them.
    if (count > 1 && !p->http_mode && !p->auto_h3_active && !strncmp(p->url, "https://", 8)) {
        p->auto_prefer_h1 = true;
        p->last_reason = MP_CURL_REASON_PROTOCOL;
        select_stream_pool(p);
        count += count < p->lane_limit; // in place of the one that stays behind
    }
    count += count > 1 && count < p->lane_limit; // for the index at the end of the film
    for (int n = 1; n < count; n++) {
        struct warm_request *warm = ta_znew(NULL, struct warm_request);
        if (!warm)
            break;
        CURL *c = curl_easy_init();
        if (!c) {
            talloc_free(warm);
            break;
        }
        warm->opening = true;
        warm->ref = (struct curl_handle_ref){
            .kind = CURL_HANDLE_WARM, .p = p, .handle = c, .blocked = true,
            .started_ns = mp_time_ns(), .fresh_connection = true,
        };
        // Two round trips for the connection, one for the answer.
        warm->until_ns = warm->ref.started_ns + MP_TIME_MS_TO_NS(6 * rtt);
        curl_easy_setopt(c, CURLOPT_PRIVATE, &warm->ref);
        curl_easy_setopt(c, CURLOPT_URL, p->origin);
        curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(c, CURLOPT_ALTSVC_CTRL, 0L);
        curl_easy_setopt(c, CURLOPT_HSTS_CTRL, (long)CURLHSTS_ENABLE);
        curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)MPCLAMP(4 * rtt, 500, 5000));
        apply_connection_identity(c, p->global, p->net_opts, ctx->hw_aes);
        curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, open_socket_cb);
        curl_easy_setopt(c, CURLOPT_OPENSOCKETDATA, c);
        if (!p->opts->allow_home) {
            curl_easy_setopt(c, CURLOPT_PREREQFUNCTION, check_peer);
            curl_easy_setopt(c, CURLOPT_PREREQDATA, c);
        }
#if HAVE_SOCKET_PROBES
        curl_easy_setopt(c, CURLOPT_CLOSESOCKETFUNCTION, close_socket_cb);
        curl_easy_setopt(c, CURLOPT_CLOSESOCKETDATA, ctx);
#endif
        if (ctx->share)
            curl_easy_setopt(c, CURLOPT_SHARE, ctx->share);
        if (start_transfer(&warm->ref) != CURLM_OK) {
            curl_easy_cleanup(c);
            talloc_free(warm);
            break;
        }
        // A prior HTTP/1.1 win may have preceded the first automatic
        // ALPN negotiation here. Only warm independent connections.
        curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        warm->next = ctx->warm;
        ctx->warm = warm;
    }
}

static bool retain_warm_request(struct dynamic_request *request)
{
    struct priv *p = request->ref.p;
    // Skips can follow each other before the first replies are there. What is
    // on its way then has used a distant connection, and can do so again.
    bool asked = p->heavy_path && !request->ref.first_byte_ns;
    if (!request->ref.pool || !(request->response_ok || asked) || request->ref.blocked || p->ctx->playback_paused ||
        !spare_connections(p) || warm_requests(p) >= p->selected_requests - 1)
        return false;
    double rtt = -1;
    const struct mp_curl_flight *flight = NULL;
#if HAVE_SOCKET_PROBES
    // A reused connection can still be waiting for the next headers.
    // Its last reply already established the protocol and round trip.
    identify_connection(&request->ref);
    for (int n = 0; n < MP_CURL_MAX_SOCKETS; n++) {
        const struct curl_socket_info *socket = &p->ctx->sockets[n];
        if (socket->fd != CURL_SOCKET_BAD && socket->http_version == 11 &&
            socket->connection_id && socket->connection_id == request->ref.connection_id) {
            rtt = socket->state.rtt_us / 1e6;
            flight = &socket->flight;
        }
    }
#endif
    double capacity = p->ctx->lane_capacity[request->ref.lane];
    size_t remaining = request->length - request->fetch_pos;
    // A fresh TCP and TLS connection pays for setup before slow
    // start. Drain a short old tail within that time, at most one
    // recent flight beyond the handshake.
    if (rtt >= .1) {
        int64_t now = mp_time_ns(), rtt_ns = MP_TIME_S_TO_NS(rtt);
        if (request->range ? !mp_curl_drain_tail(flight, now, rtt_ns, remaining,
                                                 request->ref.started_ns)
                           : !mp_curl_drain_loser(flight, now, rtt_ns, remaining))
            return false;
    } else if (rtt <= 0 || capacity <= 0 || remaining > capacity * (3 * rtt)) {
        return false;
    }
    struct warm_request *warm = ta_znew(NULL, struct warm_request);
    if (!warm)
        return false;
    // Without a validator the ranges go out with the film's own headers.
    for (struct curl_slist *header = p->range_headers ? p->range_headers : p->headers;
         header; header = header->next)
    {
        struct curl_slist *next = curl_slist_append(warm->headers, header->data);
        if (!next) {
            curl_slist_free_all(warm->headers);
            talloc_free(warm);
            return false;
        }
        warm->headers = next;
    }
    warm->rtt_ns = MP_TIME_S_TO_NS(rtt);
    warm->until_ns = warm->latest_ns = mp_time_ns() + (request->range ? 3 : 6) * warm->rtt_ns;
    if (p->heavy_path && request->range)
        warm->latest_ns += 3 * warm->rtt_ns;
    warm->left = remaining;
    warm->ref = request->ref;
    warm->ref.kind = CURL_HANDLE_WARM;
    warm->ref.blocked = true;
    end_measurement(&request->ref, false);
    request->ref.pool = NULL;
    struct curl_handle_ref **link = &p->ctx->handles;
    while (*link && *link != &request->ref)
        link = &(*link)->next;
    mp_assert(*link);
    *link = &warm->ref;
    warm->next = p->ctx->warm;
    p->ctx->warm = warm;
    curl_easy_setopt(request->curl, CURLOPT_PRIVATE, &warm->ref);
    curl_easy_setopt(request->curl, CURLOPT_HTTPHEADER, warm->headers);
    curl_easy_setopt(request->curl, CURLOPT_WRITEFUNCTION, drain_warm_bytes);
    curl_easy_setopt(request->curl, CURLOPT_WRITEDATA, warm);
    curl_easy_setopt(request->curl, CURLOPT_HEADERFUNCTION, discard_warm_bytes);
    curl_easy_setopt(request->curl, CURLOPT_HEADERDATA, NULL);
    curl_easy_setopt(request->curl, CURLOPT_NOPROGRESS, 1L);
    request->curl = NULL;
    return true;
}

static void stop_dynamic(struct priv *p)
{
    p->deferred = NULL;
    end_ring_wait(p);
    end_control_phase(p);
    // The consumer copies queue bytes without the lock; wait before the
    // storage goes away. Seek and close come from the consumer itself, but
    // a fallback is raised asynchronously on this thread.
    mp_mutex_lock(&p->mtx);
    while (p->copying) {
        p->copy_waiter = true;
        mp_cond_wait(&p->cond, &p->mtx);
    }
    p->copy_waiter = false;
    p->ctx->reorder_bytes -= stream_reorder(p);
    p->queue_open = false;
    p->range_head = p->range_count = 0;
    p->queued_bytes = 0;
    update_gap(p, 0);
    mp_mutex_unlock(&p->mtx);
    for (int n = 0; n < p->num_requests; n++) {
        struct dynamic_request *request = &p->requests[n];
        if (request->ref.pool && !(p->keep_warm && retain_warm_request(request)))
            cut_transfer(&request->ref);
        if (request->curl)
            curl_easy_cleanup(request->curl);
    }
    curl_slist_free_all(p->range_headers);
    p->range_headers = NULL;
    for (int n = 0; n < p->num_ranges; n++)
        mp_curl_range_release(&p->ranges[n].data, p->ranges[n].data.size);
    talloc_free(p->ranges);
    talloc_free(p->requests);
    if (p->queue_allocation) {
        mp_curl_budget_release_raw(&p->ctx->budget, p->queue_allocation);
        p->queue_allocation = 0;
    }
    p->ranges = NULL;
    p->requests = NULL;
    p->primary_suffix = (struct range_desc){0};
    p->num_ranges = 0;
    p->num_requests = 0;
    p->dynamic_started = false;
    if (!p->retry.primary)
        p->retry = (struct server_retry) { 0 };
    else
        p->retry.pending = 1;
}

static bool prepare_range_headers(struct priv *p)
{
    if (!p->validator)
        return true;
    struct curl_slist *headers = NULL;
    for (struct curl_slist *h = p->headers; h; h = h->next) {
        // The transport owns the validator for these exact byte ranges.
        if (strncasecmp(h->data, "If-Range:", 9) == 0)
            continue;
        struct curl_slist *next = curl_slist_append(headers, h->data);
        if (!next)
            goto fail;
        headers = next;
    }
    char *condition = ta_asprintf(NULL, "If-Range: %s", p->validator);
    if (!condition)
        goto fail;
    struct curl_slist *next = curl_slist_append(headers, condition);
    talloc_free(condition);
    if (!next)
        goto fail;
    p->range_headers = next;
    return true;

fail:
    curl_slist_free_all(headers);
    return false;
}

static void start_dynamic(struct priv *p)
{
    uint64_t segment_size = p->segment_size;
    int count = p->opts->parallel_requests;
    if (p->refreshing || p->dynamic_started || !p->dynamic_supported ||
        p->content_size <= 0 || p->primary_end < p->request_start)
    {
        return;
    }
    if (p->primary_end >= dynamic_limit(p))
        return;
    if (!p->request_start && p->main_playback && !p->ctx->state_updates)
        plan_restart(p);
    int64_t now = mp_time_ns();
    follow_origin_limit(p, now);
    bool h2_prefix_shortfall = false;
    if (p->main_playback && p->http_mode == 0 &&
        p->primary_response_ns &&
        p->primary_ref.http_version > 0 && p->primary_ref.http_version < 30 &&
        p->ctx->media_bitrate > 0)
    {
        const struct curl_handle_ref *ref = &p->primary_ref;
        double tcp_rtt_ms = -1;
        inspect_tcp_sockets(p, &tcp_rtt_ms, NULL, NULL);
        double path_rtt_ms = mp_curl_path_rtt_ms(tcp_rtt_ms, p->connect_rtt_ms, 0);
        double ttfb_ms = MP_TIME_NS_TO_S(p->primary_response_ns - ref->started_ns) * 1000;
        // One delayed answer after a burst is not a per-request cost.
        // Keep the shortest response on this path across a seek.
        double previous = shorter(p->least_ttfb_ms, p->least_ttfb_before_ms);
        p->slow_origin = mp_curl_slow_response_on_near_path(path_rtt_ms, shorter(ttfb_ms, previous));
        if (p->slow_origin && !p->opts->fixed_requests) {
            // Wait for the bounded prefix to measure body throughput. A
            // healthy TCP lane can stream through the existing ring without
            // paying the server's response delay on each queued range. Only
            // a prefix slower than slow start explains, e.g. a throttled
            // server or a proxy hiding a long path, needs parallel ranges.
            if (!p->primary_done)
                return;
            double body_seconds = MP_TIME_NS_TO_S(ref->last_progress_ns - p->primary_response_ns);
            if (ref->blocked || !mp_curl_single_request_too_slow(ref->received, body_seconds,
                    path_rtt_ms, 1.75 * p->ctx->media_bitrate / 8))
            {
                p->long_request = true;
                p->dynamic_supported = false;
                p->startup = false;
                p->selected_requests = 1;
                if (p->ctx->stream_id == p->stream_id)
                    p->ctx->selected_requests = 1;
                MP_VERBOSE(p, "keeping one streaming request (rtt %.1f ms, ttfb %.0f ms)\n",
                           path_rtt_ms, ttfb_ms);
                return;
            }
            // The completed prefix already shows that this shared HTTP/2
            // socket is too slow. Pick the parallel pool before it carries
            // any more ranges or starts a request-count trial.
            h2_prefix_shortfall = ref->http_version == 20 && !p->auto_h3_active;
        }
    }
    if (mp_curl_budget_raw_available(&p->ctx->budget) < CURL_MAX_WRITE_SIZE) {
        p->last_reason = 26;
        p->dynamic_supported = false;
        return;
    }
    int ranges = MPMAX(MP_CURL_INITIAL_RANGES, 2 * count);
    uint64_t limit = dynamic_limit(p);
    p->primary_end = MPMIN(p->primary_end, limit);
    p->next_schedule = p->primary_end;
    p->held_offset = 0;
    p->num_requests = count;
    p->num_ranges = ranges;
    // Descriptor slots and active request slots are independent. Storage is
    // admitted per range, so the configured maximum never multiplies memory.
    p->requests = ta_znew_array(NULL, struct dynamic_request, count);
    p->ranges = ta_znew_array(NULL, struct range_desc, ranges);
    if (!p->requests || !p->ranges) {
        talloc_free(p->ranges);
        talloc_free(p->requests);
        p->ranges = NULL;
        p->requests = NULL;
        p->num_requests = p->num_ranges = 0;
        p->dynamic_supported = false;
        return;
    }
    mp_mutex_lock(&p->mtx);
    p->range_head = p->range_count = 0;
    p->ordered_pos = p->queue_pos = p->primary_end;
    p->queued_bytes = 0;
    p->queue_open = false;
    mp_mutex_unlock(&p->mtx);
    p->dynamic_started = true;
    // The first pass can leave HTTP/2, and only the next one asks for the
    // count of separate connections.
    p->next_service_ns = 0;
    p->building_reserve = p->main_playback && p->startup && p->ctx->media_bitrate > 0;
    if (p->startup)
        p->startup_ns = mp_time_ns();
    if (!prepare_range_headers(p)) {
        MP_WARN(p, "could not allocate parallel range headers\n");
        p->dynamic_supported = false;
        stop_dynamic(p);
        return;
    }

    for (int n = 0; n < count; n++) {
        struct dynamic_request *request = &p->requests[n];
        request->ref.kind = CURL_HANDLE_DYNAMIC;
        request->ref.p = p;
        request->ref.lane = n;
    }

    if (h2_prefix_shortfall)
        evaluate_auto_transport(p, mp_time_ns(), true);
    fill_dynamic(p);

    MP_VERBOSE(p, "parallel ranged streaming enabled: %d requests, "
                  "%d queued %" PRIu64 " byte ranges\n",
               count, ranges, segment_size);
}

// The primary request has delivered everything before the queue: let the
// consumer read on into it.
static void open_queue(struct priv *p)
{
    mp_mutex_lock(&p->mtx);
    p->queue_open = true;
    mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);
    check_dynamic_eof(p);
}

static void fallback_dynamic(struct priv *p)
{
    if (!p->dynamic_started)
        return;
    if (copy_goes_on(p))
        p->request_start += p->request_received;
    if (p->held_primary_ns || copy_goes_on(p))
        start_request(p);
    bool resume_primary =
        p->primary_done &&
        !atomic_load_explicit(&p->aborted, memory_order_relaxed);
    if (resume_primary && p->requests_before_refusal) {
        for (int n = 0; n < p->num_requests; n++)
            p->cancelled_peer |= p->requests[n].ref.pool != NULL;
    }
    stop_dynamic(p);
    // Unread queue bytes are dropped and fetched again by one request from
    // the first byte the consumer has not taken; the ring holds only bytes
    // before the queue, so nothing is delivered twice.
    if (resume_primary) {
        mp_mutex_lock(&p->mtx);
        p->request_start = p->queue_pos;
        mp_mutex_unlock(&p->mtx);
    }
    p->dynamic_supported = false;
    p->selected_requests = 1;
    if (p->ctx->stream_id == p->stream_id) {
        p->ctx->selected_requests = 1;
        p->ctx->capacity = 0;
    }
    if (resume_primary)
        start_request(p);
}

// Coalesce simultaneous expirations before tearing down the old ranges.
// The ring still precedes the queue and the validator still belongs to the
// original file. validate_http_response checks it on the new target.
static void refresh_link(struct priv *p)
{
    if (p->stream_error || atomic_load(&p->aborted))
        return;
    // Ranges refused just before the opening request met the same old link.
    if (p->retry.refusal_ns && !p->requests_before_refusal)
        p->requests_before_refusal = MPMAX(p->recover_requests, p->selected_requests);
    bool queued = p->queue_open;
    stop_stream(p, false);
    mp_mutex_lock(&p->mtx);
    p->request_start = queued ? p->queue_pos : p->request_start + p->request_received;
    p->paused = false;
    mp_mutex_unlock(&p->mtx);
    // The single request was refused too. The old link expired, so its
    // refusal says nothing about concurrent requests on the new target.
    if (p->requests_before_refusal) {
        p->dynamic_supported = true;
        p->lane_limit = p->opts->parallel_requests;
        p->recover_lane_ns = 0;
        p->lane_probed = p->probe_held = false;
        p->selected_requests = MPMIN(p->requests_before_refusal, p->lane_limit);
        p->requests_before_refusal = 0;
        if (p->ctx->stream_id == p->stream_id)
            p->ctx->selected_requests = p->selected_requests;
    }
    p->refreshing = true;
    p->retry = (struct server_retry) { 0 };
    p->retry_count = 0;
    p->ctx->retry_attempts++;
    char *original = talloc_strdup(NULL, p->s->url);
    if (!set_request_target(p, original, true)) {
        talloc_free(original);
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }
    start_request(p);
}

// Called after detaching the easy handle. Only the worker owns the timer,
// so removal and seek cancel it without sleeping or queuing a callback.
static bool retry_transfer(struct curl_handle_ref *ref, struct range_desc *range, CURLcode code)
{
    struct priv *p = ref->p;
    // The new link replaces this transfer too. Its failure says nothing.
    if (p->deferred == refresh_link)
        return true;
    CURL *curl = ref->handle;
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    int64_t now = mp_time_ns();
    // A firewall or server can also cut it before the TLS handshake ends.
    bool closed = !status && (code == CURLE_GOT_NOTHING || code == CURLE_RECV_ERROR ||
                              code == CURLE_SEND_ERROR || code == CURLE_COULDNT_CONNECT ||
                              code == CURLE_SSL_CONNECT_ERROR);
    bool served = p->last_body_ns >= ref->started_ns;
    int *attempts = range ? &range->retry_count : &p->retry_count;
    // The refusals of one batch arrive one by one. Meanwhile an admitted
    // request can finish, and the last refusal finds nobody else at work.
    bool burst = p->retry.peer_served && !*attempts && ref->started_ns <= p->retry.refusal_ns &&
                 (status == 200 || status == 429 || status == 503 || status == 509);
    bool refused = closed && ref->http_version != 20 && !old_path(ref);
    bool extra = range && ((p->selected_requests > 1 && (served || p->learning_active)) || burst) &&
                 (status == 200 || status == 403 || status == 429 || status == 503 || status == 509 ||
                  refused);
    if (p->retry.refusal_ns && *attempts && !served && (!status || status >= 500)) {
        p->retry.outage = true;
        p->retry.peer_served = false;
    }
    // What a peer still had in its socket is no proof once it is lost too.
    if (closed && ref->received && !p->learning_active)
        p->retry.peer_served = false;
    // The server can let in the try of busy_wait() and end the connection in
    // use for it, in the middle of a reply. One lost by chance just then looks
    // the same. The limit then stays for its 180 s, which costs less than
    // another reply cut by a further try.
    if (p->busy && p->lane_limit > p->busy_lanes && status == 206 && is_recoverable_error(code)) {
        limit_lanes(p, p->busy_lanes, now);
        p->busy = 0;
        p->close_limit_ns = now + MP_TIME_S_TO_NS(180);
        origin_connections(p, p->lane_limit, now);
    }
    if (extra) {
        if (!p->retry.refusal_ns) {
            p->retry.lanes = p->lane_limit;
            p->retry.requests = p->selected_requests;
            p->retry.closes_only = true;
            // With a limit known already, a try could cost the one that serves:
            // some servers drop the older connection for a newer one.
            p->retry.busy_only = p->busy || p->lane_limit == p->opts->parallel_requests;
            p->retry.first_close_ns = now;
            p->retry.served_before_close = p->served_ranges;
        }
        p->retry.closes_only &= closed;
        p->retry.busy_only &= status == 503;
        if (!closed) {
            p->close_limit_ns = 0;
        } else if (p->lane_limit == p->opts->parallel_requests || p->close_limit_ns) {
            p->close_limit_ns = now + MP_TIME_S_TO_NS(180);
        }
        // Stop adding work immediately. A peer may still be connecting.
        // Only overlapping body data makes this a lesson for another play.
        // A lost connection also follows such data when the network goes
        // away. There only a peer that delivers afterwards proves a limit.
        limit_lanes(p, MPMIN(p->learning_active, p->selected_requests - 1), now);
        p->retry.refusal_ns = now;
        p->retry.peer_served |= served && !closed;
        p->retry.limited |= status == 200 || status == 403 || status == 429 || status == 509;
    }
    // A cut can leave a few bytes in the receive buffers. A truncated
    // 206 has a status, so it is not a refused connection above. If all
    // peers were lost together, only a finished piece proves service.
    if (p->retry.refusal_ns && p->retry.closes_only && !p->learning_active &&
        (closed || (status == 206 && is_recoverable_error(code))) &&
        now - p->retry.first_close_ns <= MP_TIME_S_TO_NS(2) &&
        p->served_ranges == p->retry.served_before_close)
    {
        p->retry.peer_served = false;
        p->retry.outage = true;
    }
    // On a one-request server the first GET after cancellation can race
    // the old socket closing. Back off once before treating it as a refusal
    // of the single request. A successful response clears the flag too.
    bool overlap = !range && p->cancelled_peer && expired_link(status);
    if (overlap)
        p->cancelled_peer = false;
    // A busy peer can refuse just the extra connection. Only a request
    // alone can show that the redirect was spent on the opening GET.
    // A lookup or connection can time out before we send any request.
    long sent = 0;
    if (!status && *attempts && is_recoverable_error(code))
        curl_easy_getinfo(curl, CURLINFO_REQUEST_SIZE, &sent);
    if (p->plain_target && p->probed && !p->refreshing && !p->target_reused &&
        !overlap && !extra && !p->learning_active && (expired_link(status) || sent > 0))
    {
        p->single_use = true;
        if (range)
            p->requests_before_refusal = MPMAX(p->recover_requests, p->selected_requests);
        p->deferred = refresh_link;
        return true;
    }
    if (expired_link(status) && !overlap && !extra) {
        // Some origins refuse concurrent requests even with a valid link.
        // Only the subsequent single request can establish expiry.
        if (range) {
            p->requests_before_refusal = MPMAX(p->recover_requests, p->selected_requests);
            defer_fallback(p);
            return true;
        }
        long followed = 0;
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_COUNT, &followed);
        if ((p->redirects || followed) && !p->refreshing) {
            p->deferred = refresh_link;
        } else {
            // Only a terminal opening refusal proves the replacement is
            // missing. A range or an expired redirect can still recover.
            if (!p->probed && !p->nested && (status == 404 || status == 410))
                atomic_store(&p->global->http_missing, true);
            MP_ERR(p, "HTTP %ld, access denied\n", status);
            request_failed(p, MPV_ERROR_LOADING_FAILED);
        }
        return true;
    }
    // Some file hosts answer 509 to too many connections, and also once
    // the traffic of an account is used up. Then a single one gets it too.
    if (status == 509 && !extra && *attempts >= p->opts->max_retries) {
        if (range && p->selected_requests > 1) {
            defer_fallback(p);
        } else {
            MP_ERR(p, "HTTP 509, bandwidth limit exceeded\n");
            request_failed(p, MPV_ERROR_LOADING_FAILED);
        }
        return true;
    }
    if (!server_busy(status) && !overlap && !extra) {
        // While nobody is served the count of attempts says nothing. The
        // deadline ends an established film once nothing is left to play.
        bool away = range && p->retry.outage;
        away |= !status && p->probed && p->seekable && !served;
        if (!is_recoverable_error(code) || (!away && *attempts >= p->opts->max_retries))
            return false;
        // A live body cannot resume at a byte offset. A segment open
        // belongs to an existing playback and can retry from the start.
        if (!range && !p->seekable && (p->probed || !p->nested))
            return false;
    }

    if (p->confirming_outage && !p->probed) {
        request_failed(p, MPV_ERROR_NETWORK);
        return true;
    }
    int64_t delay = MP_TIME_MS_TO_NS(250 << MPMIN(*attempts, 4));
    curl_off_t after = 0; // libcurl parses both HTTP dates and delta-seconds
    curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &after);
    if (!p->retry.pending)
        p->retry.deadline_ns = 0;
    bool opening = !p->probed && !p->nested;
    int64_t clock = opening ? p->ctx->pass_ns : learning_time(p->ctx, p->ctx->pass_ns);
    int64_t left = p->retry.deadline_ns ? p->retry.deadline_ns - clock
                                        : MP_TIME_S_TO_NS(opening ? 5 : 15);
    if (after > 0)
        delay = MP_TIME_S_TO_NS(after > MP_TIME_NS_TO_S(left) ? MPMIN(4, after) : after);
    p->retry.must_wait |= !extra || *attempts > 0;
    p->retry.after |= after > 0;
    if (extra && after > 0)
        p->recover_lane_ns = MPMAX(p->recover_lane_ns,
                                   now + MP_TIME_S_TO_NS(MPMIN(after, 3600)));
    // The next slot to take the hole must not try another stale spare.
    // A refused new connection can still use an admitted peer.
    if (film_version(p) == 11 && reused_connection(curl) &&
        (closed || code == CURLE_OPERATION_TIMEDOUT || code == CURLE_PARTIAL_FILE ||
         code == CURLE_RECV_ERROR || code == CURLE_SEND_ERROR)) {
        if (range)
            range->fresh_connection = true;
        else
            ref->fresh_connection = true;
        if (code == CURLE_OPERATION_TIMEDOUT)
            retire_stale_batch(ref);
    }
    bool *pending = range ? &range->retry_pending : &p->retry.primary;
    if (!*pending) {
        *pending = true;
        p->retry.pending++;
    }
    p->retry.resume_ns = MPMAX(p->retry.resume_ns, now + delay);
    (*attempts)++;
    p->ctx->retry_attempts++;
    MP_WARN(p, "Transfer failed (HTTP %ld, curl %d), retrying in %.2f s\n",
            status, (int)code, MP_TIME_NS_TO_S(delay));
    return true;
}

static void on_dynamic_done(struct dynamic_request *request, CURLcode code)
{
    struct priv *p = request->ref.p;
    struct range_desc *range = request->range;
    bool aborted = atomic_load_explicit(&p->aborted, memory_order_relaxed);
    request->range = NULL;
    if (range == &p->primary_suffix) {
        range->request = NULL;
        if (aborted || p->stream_error)
            return;
        if (code == CURLE_OK && request->response_ok && request->fetch_pos == request->length) {
            if (p->primary_ref.pool)
                cut_transfer(&p->primary_ref);
            mp_mutex_lock(&p->mtx);
            size_t left = range->end - p->request_start - p->request_received;
            ring_commit(p, left);
            p->request_received += left;
            mp_cond_broadcast(&p->cond);
            mp_mutex_unlock(&p->mtx);
            p->ctx->rescues_won++;
            on_done(p, CURLE_OK);
        } else if (!p->primary_ref.pool) {
            p->request_start += p->request_received;
            start_request(p);
        }
        return;
    }
    if (!range || p->stream_error)
        return;
    if (range->challenger && (range->challenger == request || range->request == request)) {
        // The other transfer still owns the same validated bytes. A failed
        // race must not discard it or turn one slow request into a protocol
        // failure. Server refusals still set the normal backoff and ceiling.
        if (range->request == request)
            range->request = range->challenger;
        range->challenger = NULL;
        long status = 0;
        curl_easy_getinfo(request->curl, CURLINFO_RESPONSE_CODE, &status);
        if (request->ref.home_denied)
            request_failed(p, MPV_ERROR_LOADING_FAILED);
        else if (!aborted && (server_busy(status) || expired_link(status))) {
            struct server_retry before = p->retry;
            retry_transfer(&request->ref, range, code);
            // The survivor owns the bytes. Back off new work without
            // queuing a third copy or leaving a retry timer stranded.
            retry_succeeded(p, &range->retry_pending);
            // Retry-After answers this one copy. The admitted requests
            // need only the pause that ends a batch of refusals, and
            // another missing range keeps its own time.
            p->retry.resume_ns = p->retry.pending ? before.resume_ns
                                                  : mp_time_ns() + MP_TIME_MS_TO_NS(250);
            p->retry.must_wait = p->retry.pending && before.must_wait;
            p->retry.after = p->retry.pending && before.after;
        } else if (!aborted && p->evidence_http == 20 &&
                   (code == CURLE_HTTP2_STREAM ||
                    (!request->response_ok && is_recoverable_error(code))))
        {
            // A reset can also surface as a failed connection if curl
            // retries REFUSED_STREAM on a new socket. Reduce concurrency
            // without downgrading or retrying the surviving transfer.
            limit_lanes(p, p->selected_requests - 1, mp_time_ns());
        }
        return;
    }
    // A strong-validator range is published, readable and recyclable once
    // its last byte arrives. How its connection then ends cannot change
    // those bytes, and must neither retry nor touch a recycled descriptor.
    if (range->request != request || range->complete) {
        if (range->request == request)
            range->request = NULL;
        if (!aborted) {
            fill_dynamic(p);
            check_dynamic_eof(p);
        }
        return;
    }
    // Every byte of the validated range arrived in one response, whatever
    // the result code: a lost terminator, a reset, or our refusal of bytes
    // past the range is not a reason to fetch it again.
    bool whole = request->response_ok && request->fetch_pos == request->length;
    if (whole && !aborted) {
        publish_range(p, range, mp_time_ns(), true);
        range->request = NULL;
        fill_dynamic(p);
        check_dynamic_eof(p);
        return;
    }
    range->request = NULL;

    if (request->ref.home_denied && code != CURLE_OK) {
        MP_ERR(p, "Home network connection denied.\n");
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }

    bool response_rejected = !request->response_ok &&
                             (code == CURLE_OK || code == CURLE_WRITE_ERROR);
    bool downgraded = !aborted && downgrade_http(p, &request->ref, range, code);
    if (!aborted && retry_transfer(&request->ref, range, code))
        return;
    bool recoverable = !aborted && (downgraded ||
        (response_rejected && range->retry_count < p->opts->max_retries));
    if (recoverable) {
        range->retry_count++;
        p->ctx->retry_attempts++;
        const char *reason = response_rejected
            ? "HTTP range rejected" : curl_easy_strerror(code);
        MP_WARN(p, "%s, retrying parallel range (#%d)\n",
                reason, range->retry_count);
        uint64_t generation = request->ref.generation;
        if (start_range_transfer(request, range)) {
            if (generation != p->generation)
                p->transitioning++;
            request->ref.generation = generation;
        }
        return;
    }

    if (!aborted) {
        MP_WARN(p, "parallel range failed; continuing with one request\n");
        defer_fallback(p);
    }
}

static void log_curl_error(struct priv *p, const char *what, CURLcode code)
{
    MP_ERR(p, "%s: %s\n", what, curl_easy_strerror(code));
    if (code == CURLE_PEER_FAILED_VERIFICATION ||
        code == CURLE_SSL_CACERT_BADFILE)
    {
        MP_ERR(p,
            "TLS certificate verification failed.\n"
            "This usually means an outdated CA bundle, a self-signed "
            "certificate,\nor a MITM proxy on your network. To bypass at "
            "your own risk, pass\n--tls-verify=no.\n");
    }
}

static void on_done(struct priv *p, CURLcode code)
{
    bool aborted = atomic_load_explicit(&p->aborted, memory_order_relaxed);
    // Its copy is already receiving the rest. on_dynamic_done() goes on.
    if (code != CURLE_OK && !aborted && copy_goes_on(p) && p->primary_suffix.request->response_ok &&
        p->request_start + p->request_received < p->primary_end)
        return;
    cancel_primary_suffix(p);

    char *redirect = p->redirect;
    p->redirect = NULL;
    if (redirect && !aborted) {
        if (set_request_target(p, redirect, false)) {
            start_request(p);
            return;
        }
        talloc_free(redirect);
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }
    talloc_free(redirect);

    if (p->primary_ref.home_denied && code != CURLE_OK) {
        MP_ERR(p, "Home network connection denied.\n");
        request_failed(p, MPV_ERROR_LOADING_FAILED);
        return;
    }

    if (!p->probed && !aborted && p->whole_file && p->reply_ranged) {
        start_request(p);
        return;
    }

    if (!p->probed && !aborted && downgrade_http(p, &p->primary_ref, NULL, code)) {
        start_request(p);
        return;
    }
    if (!p->probed) {
        if (!aborted && retry_transfer(&p->primary_ref, NULL, code))
            return;
        // Connection died before any headers arrived.
        if (code != CURLE_OK && !aborted)
            log_curl_error(p, "error", code);
        request_failed(p, is_recoverable_error(code) ? MPV_ERROR_NETWORK
                                                     : MPV_ERROR_LOADING_FAILED);
        return;
    }

    // Roll completed bytes into request_start so retries and chunk
    // continuations resume at the next missing byte.
    uint64_t received = p->request_received;
    if (received)
        p->retry_count = 0;
    p->request_start += received;
    p->request_received = 0;
    // A reply that delivered its whole range is complete, even if its
    // connection then failed or it overran the range: retrying from its end
    // would fetch bytes the parallel queue also delivers.
    bool whole = p->response_ok && p->primary_end && p->request_start == p->primary_end;

    if (p->reply_eof && !aborted) {
        // The reply marked the end of the file and its body was dropped, so
        // the curl result means nothing.
        mp_mutex_lock(&p->mtx);
        p->stream_eof = true;
        mp_cond_broadcast(&p->cond);
        mp_mutex_unlock(&p->mtx);
        return;
    }

    if ((code == CURLE_OK || whole) && p->response_ok && !aborted) {
        p->primary_retry_h2 = false;
        p->retry_count = 0;
        p->refreshing = false;
        if (p->dynamic_supported) {
            p->primary_done = p->request_start == p->primary_end;
            // It is the first range of the opening batch. Others that are
            // still without an answer now may be waiting for its connection.
            if (p->dynamic_started && p->primary_done)
                p->served_ranges++;
            if (p->leaving && p->primary_done) {
                mp_mutex_lock(&p->mtx);
                p->leaving = false;
                mp_cond_broadcast(&p->cond);
                mp_mutex_unlock(&p->mtx);
                return;
            }
            if (!p->dynamic_started)
                start_dynamic(p);
            if (p->dynamic_started) {
                if (!p->primary_done) {
                    // A valid capped suffix may need several primary replies
                    // before reaching the already scheduled queue boundary.
                    start_request(p);
                    return;
                }
                fill_dynamic(p);
                open_queue(p);
                return;
            }
        }

        // Keep requesting from where this reply stopped: requests are
        // chunked, servers cap their replies, and with an unknown size only
        // a 416 marks the end.
        bool more = p->seekable &&
                    (p->opts->max_request_size > 0 || p->reply_ranged);
        bool past_size = p->content_size >= 0 && p->request_start >= p->content_size;
        bool past_end = p->request_end > 0 && p->request_start >= p->request_end;
        if (more && !past_size && !past_end) {
            if (!received) {
                // The same request would be repeated forever.
                MP_ERR(p, "Server sent back no data at offset %" PRIu64 "\n",
                       p->request_start);
                request_failed(p, MPV_ERROR_LOADING_FAILED);
                return;
            }
            start_request(p);
            return;
        }

        mp_mutex_lock(&p->mtx);
        p->stream_eof = true;
        mp_cond_broadcast(&p->cond);
        mp_mutex_unlock(&p->mtx);
        return;
    }

    // Retry transport failures and invalid HTTP responses from the next
    // missing byte. Never append an error body to the media stream.
    bool response_rejected = !p->response_ok &&
                             (code == CURLE_OK || code == CURLE_WRITE_ERROR);
    bool downgraded = !aborted && downgrade_http(p, &p->primary_ref, NULL, code);
    if (!aborted && retry_transfer(&p->primary_ref, NULL, code))
        return;
    bool recoverable = !aborted && p->seekable && (downgraded ||
        (response_rejected && p->retry_count < p->opts->max_retries));
    if (recoverable) {
        p->retry_count++;
        p->ctx->retry_attempts++;
        const char *reason = response_rejected
            ? "HTTP response rejected" : curl_easy_strerror(code);
        MP_WARN(p, "%s, retrying (#%d) from %" PRIu64 "\n",
                reason, p->retry_count, p->request_start);
        uint64_t generation = p->primary_ref.generation;
        start_request(p);
        if (p->primary_ref.pool && generation != p->generation) {
            p->primary_ref.generation = generation;
            p->transitioning++;
        }
        return;
    }

    if (!aborted) {
        if (response_rejected)
            MP_ERR(p, "HTTP response rejected\n");
        else
            log_curl_error(p, "transfer failed", code);
    }

    request_failed(p, !response_rejected && is_recoverable_error(code)
                      ? MPV_ERROR_NETWORK : MPV_ERROR_LOADING_FAILED);
}

static void on_cancel(void *ctx)
{
    struct priv *p = ctx;
    atomic_store(&p->aborted, true);
    mp_mutex_lock(&p->mtx);
    mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);
    // The reader wakes immediately and its removal wakes the multi.
}

// Configuration and initial setup

// Playback can require these fields on another server. Match the whole
// name and never forward a second line embedded in an allowed field.
static bool playback_header(const char *field)
{
    bstr name, value;
    if (strpbrk(field, "\r\n") || !bstr_split_tok(bstr0(field), ":", &name, &value))
        return false;
    return !bstrcasecmp0(name, "User-Agent") || !bstrcasecmp0(name, "Referer") ||
           !bstrcasecmp0(name, "Origin") || !bstrcasecmp0(name, "Accept") ||
           !bstrcasecmp0(name, "Accept-Language");
}

static struct curl_slist *build_header_list(struct priv *p, bool original)
{
    struct curl_slist *list = NULL;
    bool full = original && !p->foreign_nested;
    const char *referrer = p->net_opts->referrer;
    if (referrer && referrer[0] && !strpbrk(referrer, "\r\n")) {
        char *h = talloc_asprintf(NULL, "Referer: %s", referrer);
        list = curl_slist_append(list, h);
        talloc_free(h);
    }
    char **fields = p->net_opts->http_header_fields;
    for (int i = 0; fields && fields[i]; i++) {
        if (full || playback_header(fields[i]))
            list = curl_slist_append(list, fields[i]);
    }
    list = curl_slist_append(list, "Icy-MetaData: 1");
    return list;
}

static void apply_request_origin(struct priv *p, CURL *c, struct curl_slist *headers)
{
    curl_easy_setopt(c, CURLOPT_URL, p->url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    struct mp_network_opts net = *p->net_opts;
    if (p->redirects) {
        net.tls_cert_file = net.tls_key_file = NULL;
        curl_easy_setopt(c, CURLOPT_SSLCERT, NULL);
        curl_easy_setopt(c, CURLOPT_SSLKEY, NULL);
    }
    apply_connection_identity(c, p->global, &net, p->ctx->hw_aes);
    if (!p->redirects && net.cookies_enabled) {
        curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");
        bstr buf = p->cookies;
        while (buf.len) {
            bstr line = bstr_strip_linebreaks(bstr_getline(buf, &buf));
            if (line.len) {
                char *value = bstrto0(NULL, line);
                curl_easy_setopt(c, CURLOPT_COOKIELIST, value);
                talloc_free(value);
            }
        }
    }
}

static CURL *setup_curl(struct curl_handle_ref *ref)
{
    struct priv *p = ref->p;
    bool primary = ref->kind == CURL_HANDLE_PRIMARY;
    CURL *c = ref->handle = curl_easy_init();
    if (!c)
        return NULL;
    if (p->ctx->share)
        curl_easy_setopt(c, CURLOPT_SHARE, p->ctx->share);
    curl_easy_setopt(c, CURLOPT_PRIVATE, ref);
    if (p->opts->spare_seconds > 0)
        curl_easy_setopt(c, CURLOPT_MAXAGE_CONN, (long)p->opts->spare_seconds);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, primary ? write_callback : dynamic_write_callback);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, primary ? (void *)p : (void *)ref);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, primary ? header_callback : dynamic_header_callback);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, primary ? (void *)p : (void *)ref);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xferinfo_callback);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, p);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);

    // Enable verbose output with trace level logging.
    curl_easy_setopt(c, CURLOPT_VERBOSE, mp_msg_test(p->log, MSGL_TRACE) ? 1L : 0L);
    curl_easy_setopt(c, CURLOPT_DEBUGFUNCTION, debug_callback);
    curl_easy_setopt(c, CURLOPT_DEBUGDATA, p);

    bool identity = p->start_offset > 0 || p->request_end > 0 ||
                    p->opts->max_request_size > 0;
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, identity ? "identity" : "");
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, (long)p->opts->max_redirects);
    // Alt-Svc is evidence, never permission for curl to silently upgrade.
    curl_easy_setopt(c, CURLOPT_ALTSVC_CTRL, 0L);
    curl_easy_setopt(c, CURLOPT_HSTS_CTRL, (long)CURLHSTS_ENABLE);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    // Larger reads may reduce receive calls. Curl still splits body output
    // at CURL_MAX_WRITE_SIZE; this does not enlarge write callbacks.
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, (long)p->opts->read_size);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS,
                     (long)(p->opts->connect_timeout * 1000));
    // Abort a transfer that receives nothing for --network-timeout seconds,
    // as lavf's socket timeout does, so a connection that went quiet without
    // closing is retried instead of starving the demuxer indefinitely.
    // libcurl skips the check while a transfer is paused on a full ring.
    if (p->net_opts->timeout > 0) {
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME,
                         (long)MPMAX(1, ceil(p->net_opts->timeout)));
    }

    apply_request_origin(p, c, !primary && p->range_headers ? p->range_headers : p->headers);
    curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, open_socket_cb);
    curl_easy_setopt(c, CURLOPT_OPENSOCKETDATA, c);
    if (!p->opts->allow_home) {
        curl_easy_setopt(c, CURLOPT_PREREQFUNCTION, check_peer);
        curl_easy_setopt(c, CURLOPT_PREREQDATA, c);
    }
#if HAVE_SOCKET_PROBES
    curl_easy_setopt(c, CURLOPT_CLOSESOCKETFUNCTION, close_socket_cb);
    curl_easy_setopt(c, CURLOPT_CLOSESOCKETDATA, p->ctx);
#endif
    return c;
}

// stream_curl implementation

static void sample_consumer_cpu(struct priv *p)
{
    int64_t now = mp_time_ns();
    if (now < p->next_consumer_cpu_ns)
        return;
    p->next_consumer_cpu_ns = now + RATE_BUCKET_NS;
    struct curl_ctx *ctx = p->ctx;
    if (!consumer_thread_generation)
        consumer_thread_generation = atomic_fetch_add_explicit(&next_consumer_generation, 1, memory_order_relaxed);
    mp_mutex_lock(&ctx->state_lock);
    struct curl_consumer_cpu *sample = p->consumer_cpu_slot ? &ctx->consumer_cpu[p->consumer_cpu_slot - 1] : NULL;
    if (sample && sample->generation != consumer_thread_generation) {
        release_consumer_cpu(p);
        sample = NULL;
    }
    if (!sample) {
        struct curl_consumer_cpu *free_slot = NULL;
        for (int n = 0; n < MP_CURL_MAX_CONSUMERS; n++) {
            struct curl_consumer_cpu *slot = &ctx->consumer_cpu[n];
            if (slot->users && slot->generation == consumer_thread_generation) {
                sample = slot;
                break;
            }
            if (!slot->users && !free_slot)
                free_slot = slot;
        }
        if (!sample && free_slot) {
            sample = free_slot;
            *sample = (struct curl_consumer_cpu) { .generation = consumer_thread_generation, .last_cpu_ns = -1 };
        }
        if (sample) {
            sample->users++;
            p->consumer_cpu_slot = sample - ctx->consumer_cpu + 1;
        }
    }
    if (!sample) {
        ctx->consumer_snapshot_truncated = true;
        ctx->consumer_cpu_incomplete = true;
    } else if (now >= sample->next_sample_ns) {
        int64_t cpu = mp_thread_cpu_time_ns(mp_thread_current_id());
        sample->valid = cpu >= 0;
        ctx->consumer_cpu_seen = true;
        ctx->consumer_cpu_incomplete |= !sample->valid;
        if (sample->valid && sample->last_cpu_ns >= 0 && cpu >= sample->last_cpu_ns)
            sample->total_ns += cpu - sample->last_cpu_ns;
        sample->last_cpu_ns = cpu;
        sample->next_sample_ns = now + RATE_BUCKET_NS;
    }
    mp_mutex_unlock(&ctx->state_lock);
}

// A queued demuxer seek discards a blocked read, but unlike stop it cannot
// cancel the whole stream. Check it only while waiting for network I/O.
static bool wait_for_io(struct priv *p)
{
    struct demuxer *d = p->s->reader;
    if (!d) {
        mp_cond_wait(&p->cond, &p->mtx);
        return true;
    }
    if (!demux_read_interrupted(d))
        mp_cond_timedwait(&p->cond, &p->mtx, MP_TIME_MS_TO_NS(50));
    return !demux_read_interrupted(d);
}

static size_t tail_write_callback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    struct tail_request *tail = userdata;
    struct priv *p = tail->ref.p;
    size_t bytes = size * nmemb;
    if (bytes > tail->size - tail->received)
        return CURL_WRITEFUNC_ERROR;
    memcpy(tail->data + tail->received, ptr, bytes);
    tail->ref.last_progress_ns = mp_time_ns();
    mp_mutex_lock(&p->mtx);
    tail->received += bytes;
    mp_cond_broadcast(&p->cond);
    mp_mutex_unlock(&p->mtx);
    return bytes;
}

static size_t tail_header_callback(char *buffer, size_t size, size_t nitems, void *userdata)
{
    struct tail_request *tail = userdata;
    struct priv *p = tail->ref.p;
    CURL *c = tail->ref.handle;
    size_t bytes = size * nitems;
    struct bstr line = bstr_strip_linebreaks((bstr){buffer, bytes});
    char *redirect = cross_origin_location(p, c, line);
    if (redirect) {
        talloc_free(redirect);
        return 0;
    }
    long resp = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &resp);
    if (line.len > 0 || resp < 200 || (resp >= 300 && resp < 400))
        return bytes;
    uint64_t start = 0, end = 0;
    int64_t total = -1;
    bool valid = resp == 206 && same_validator(p, c) && identity_encoding(c) &&
        parse_exact_content_range(header_value(c, "Content-Range"), &start, &end, &total) &&
        start == tail->start && end == tail->start + tail->size && total == p->content_size;
    return valid ? bytes : 0;
}

// The reader wants the last bytes of a distant film. Leave the requests for
// its picture alone and fetch these beside them.
static void start_tail(void *arg)
{
    struct seek_request *seek = arg;
    struct priv *p = seek->p;
    uint64_t start = seek->pos;
    drop_tail(p);
    if (!p->distant || !p->dynamic_started || p->stream_error || p->request_end ||
        p->retry.pending || p->retry.resume_ns || p->pool_transition ||
        p->lane_limit < p->opts->parallel_requests || start < p->next_schedule ||
        start >= (uint64_t)p->content_size || p->content_size - start > 1 << 20)
        return;
    size_t size = p->content_size - start;
    if (!mp_curl_budget_reserve_raw(&p->ctx->budget, size))
        return;
    struct tail_request *tail = p->beside = talloc_zero(NULL, struct tail_request);
    tail->ref = (struct curl_handle_ref){.kind = CURL_HANDLE_WARM, .p = p, .blocked = true};
    tail->start = start;
    tail->size = size;
    tail->data = talloc_size(tail, size);
    CURL *c = setup_curl(&tail->ref);
    if (!c) {
        drop_tail(p);
        return;
    }
    char range[64];
    snprintf(range, sizeof(range), "%" PRIu64 "-%" PRIu64, start, start + size - 1);
    curl_easy_setopt(c, CURLOPT_RANGE, range);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, tail_write_callback);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, tail);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, tail_header_callback);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, tail);
    tail->ref.last_progress_ns = mp_time_ns();
    tail->waiting = true;
    transfer_tail(p);
}

// Whether the reader can move without disturbing any request of the film.
static bool seek_beside(struct priv *p, int64_t pos)
{
    uint64_t kept = p->read_pos - p->opening_size;
    if ((p->opening_size || p->reading_tail) && pos >= kept && pos <= p->read_pos) {
        p->opening_pos = pos - kept;
        p->reading_tail = false;
        return true;
    }
    if (p->reading_tail && pos >= p->beside->start) {
        p->tail_pos = pos - p->beside->start;
        return true;
    }
    if (!p->s->distant || p->tail_failed)
        return false;
    struct seek_request seek = {p, pos};
    mp_dispatch_run(p->ctx->dispatch, start_tail, &seek);
    p->reading_tail = p->beside;
    p->tail_pos = 0;
    return p->reading_tail;
}

static int curl_seek(struct stream *s, int64_t pos);

// Whether a jump should let the reply end that uses the only connection.
static void leave_reply(void *arg)
{
    struct priv *p = arg;
    double rtt_ms = shortest_rtt_ms(p);
    uint64_t left = p->primary_end - p->request_start - p->request_received;
    bool alone = p->primary_ref.pool && p->response_ok;
    for (struct curl_handle_ref *ref = p->ctx->handles; ref; ref = ref->next)
        alone &= ref->p != p || ref == &p->primary_ref;
    mp_mutex_lock(&p->mtx);
    p->leaving = alone && p->main_playback && p->dynamic_supported && !p->paused && !p->stream_error &&
        p->primary_ref.http_version == 11 && rtt_ms > 0 && rtt_ms <= 10 &&
        left <= 256 << 10 && left <= p->buffer_size - p->count;
    mp_mutex_unlock(&p->mtx);
}

// Nearby these bytes are here sooner than a new connection. Its first packet
// could also get lost behind them, and that costs a second.
static void finish_reply(struct priv *p)
{
    mp_dispatch_run(p->ctx->dispatch, leave_reply, p);
    int64_t until = mp_time_ns() + MP_TIME_MS_TO_NS(50);
    mp_mutex_lock(&p->mtx);
    while (p->leaving && !atomic_load(&p->aborted) && mp_time_ns() < until)
        mp_cond_timedwait_until(&p->cond, &p->mtx, until);
    mp_mutex_unlock(&p->mtx);
}

static int read_tail(struct priv *p, void *buffer, int max_len)
{
    struct tail_request *tail = p->beside;
    mp_mutex_lock(&p->mtx);
    while (tail->received <= p->tail_pos && p->tail_pos < tail->size && !tail->failed &&
           !atomic_load(&p->aborted) && wait_for_io(p))
    {
    }
    size_t copy = tail->received > p->tail_pos ? MPMIN(max_len, tail->received - p->tail_pos) : 0;
    bool failed = !copy && tail->failed;
    mp_mutex_unlock(&p->mtx);
    memcpy(buffer, tail->data + p->tail_pos, copy);
    p->tail_pos += copy;
    if (!failed || atomic_load(&p->aborted))
        return copy;
    // Ask for the rest as for any other place in the film.
    p->tail_failed = true;
    p->reading_tail = false;
    uint64_t pos = tail->start + p->tail_pos;
    TA_FREEP(&p->opening);
    p->opening_size = p->opening_pos = 0;
    return curl_seek(p->s, pos) ? p->s->fill_buffer(p->s, buffer, max_len) : 0;
}

static void keep_opening(struct priv *p, const uint8_t *data, size_t bytes)
{
    if (p->read_pos - p->start_offset == p->opening_size) {
        // The distance can change. Without a gap or not at all.
        if (p->s->distant && p->opening_size + bytes <= 512 << 10) {
            if (!p->opening)
                p->opening = talloc_size(NULL, 512 << 10);
            memcpy(p->opening + p->opening_size, data, bytes);
            p->opening_size += bytes;
            p->opening_pos = p->opening_size;
        } else {
            TA_FREEP(&p->opening);
            p->opening_size = p->opening_pos = 0;
        }
    }
    p->read_pos += bytes;
}

static int curl_fill_buffer(struct stream *s, void *buffer, int max_len)
{
    struct priv *p = s->priv;
    if (max_len <= 0)
        return 0;
    if (p->reading_tail)
        return read_tail(p, buffer, max_len);
    if (p->opening_pos < p->opening_size) {
        size_t kept = MPMIN(max_len, p->opening_size - p->opening_pos);
        memcpy(buffer, p->opening + p->opening_pos, kept);
        p->opening_pos += kept;
        return kept;
    }
    sample_consumer_cpu(p);

    mp_mutex_lock(&p->mtx);

    // The ring holds bytes before the queue, so it is always drained first.
    while (p->count == 0 && !(p->queue_open && p->ordered_pos > p->queue_pos) &&
           !p->stream_eof && !p->stream_error &&
           !atomic_load_explicit(&p->aborted, memory_order_relaxed))
    {
        int64_t started = mp_time_ns();
        p->consumer_wait_started_ns = started;
        p->consumer_waiting = true;
        update_gap(p, started);
        bool resume = wait_for_io(p);
        int64_t now = mp_time_ns();
        p->consumer_wait_ns += now - started;
        p->consumer_wait_started_ns = 0;
        p->consumer_waiting = false;
        update_gap(p, now);
        sample_consumer_cpu(p);
        if (!resume)
            break;
    }

    size_t copy = MPMIN((size_t)max_len, p->count);
    bool service = false;
    if (copy > 0) {
        size_t head_chunk = MPMIN(p->buffer_size - p->head, copy);
        memcpy(buffer, p->buffer + p->head, head_chunk);
        memcpy((char *)buffer + head_chunk, p->buffer, copy - head_chunk);
        p->head = (p->head + copy) % p->buffer_size;
        p->count -= copy;
    } else if (p->queue_open && p->ordered_pos > p->queue_pos &&
               !p->stream_error)
    {
        // Claim published bytes of the oldest range and copy them without
        // the lock every curl callback needs. Published bytes never change
        // and the storage stays until consumed; a fallback waits for us.
        struct range_desc *range = &p->ranges[p->range_head];
        size_t offset = range->consumed;
        copy = MPMIN((size_t)max_len, range->published - offset);
        p->copying = true;
        mp_mutex_unlock(&p->mtx);
        mp_curl_range_read(&range->data, offset, buffer, copy);
        mp_mutex_lock(&p->mtx);
        p->copying = false;
        if (p->copy_waiter)
            mp_cond_broadcast(&p->cond);
        range->consumed += copy;
        service = offset / MP_CURL_BLOCK_SIZE != range->consumed / MP_CURL_BLOCK_SIZE;
        p->queue_pos += copy;
        p->queued_bytes -= copy;
        if (range->complete && range->consumed == range->end - range->start) {
            p->range_head = (p->range_head + 1) % p->num_ranges;
            p->range_count--;
            service = true;
        }
    }

    service |= p->paused && !p->stream_eof && !p->stream_error &&
               p->buffer_size - p->count >= p->buffer_size / 2;
    if (service) {
        p->coalesced_wakeups += p->service_pending;
        service = !p->service_pending;
        p->service_pending = true;
    }
    s->cache_room -= MPMIN(s->cache_room, copy);
    p->cache_room = s->cache_room;
    s->distant = p->distant;
    p->delivered_bytes += copy;
    s->read_error = copy ? 0 : p->stream_error;
    update_gap(p, 0);

    mp_mutex_unlock(&p->mtx);

    if (service)
        mp_dispatch_enqueue(p->ctx->dispatch, service_stream, p);

    keep_opening(p, buffer, copy);
    return copy;
}

static int curl_seek(struct stream *s, int64_t pos)
{
    struct priv *p = s->priv;
    if (pos < 0)
        return 0;
    struct seek_request seek = {p, pos, p->jump};
    s->read_error = 0;
    if (seek_beside(p, pos))
        return 1;
    finish_reply(p);
    TA_FREEP(&p->opening);
    p->opening_size = p->opening_pos = 0;
    p->reading_tail = false;
    p->read_pos = pos;
    mp_mutex_lock(&p->mtx);
    p->cache_room = s->cache_room;
    mp_mutex_unlock(&p->mtx);
    mp_dispatch_run(p->ctx->dispatch, seek_stream, &seek);
    return 1;
}

static int64_t curl_get_size(struct stream *s)
{
    struct priv *p = s->priv;
    mp_mutex_lock(&p->mtx);
    int64_t size = p->content_size;
    mp_mutex_unlock(&p->mtx);
    return size;
}

static void use_file_bitrate(struct priv *p)
{
    struct curl_ctx *ctx = p->ctx;
    if (!p->main_playback || p->nested || ctx->stream_id != p->stream_id ||
        file_average(ctx) > 0 || !p->file_bitrate)
        return;
    ctx->file_bitrate = p->file_bitrate;
    ctx->media_bitrate = MPMAX(ctx->media_bitrate, p->file_bitrate);
    // The header may itself have taken the whole startup interval.
    // Give the opening planner its first look at the actual demand.
    if (p->dynamic_started && !p->long_request && !ctx->state_updates) {
        p->startup = true;
        p->building_reserve = true;
        p->next_service_ns = 0;
    }
}

struct file_rate {
    struct priv *p;
    double rate;
};

static void set_file_bitrate(void *arg)
{
    struct file_rate *file = arg;
    file->p->file_bitrate = file->rate;
    use_file_bitrate(file->p);
}

static void promote_stream(void *arg)
{
    struct priv *p = arg;
    if (p->main_playback)
        return;
    p->main_playback = true;
    mp_mutex_lock(&p->mtx);
    p->distant = p->probed && shortest_rtt_ms(p) >= 100;
    mp_mutex_unlock(&p->mtx);
    forget_playback(p->ctx);
    // It was opened while the film before it played. Take the settings made
    // for it, and let nothing it measured under the old ones replace them.
    if (p->ctx->epoch && p->epoch != p->ctx->epoch) {
        const struct mp_curl_control *policy = &p->ctx->configured;
        p->epoch = p->ctx->epoch;
        bool limited = p->lane_limit < p->opts->parallel_requests;
        p->opts->fixed_requests = policy->fixed_requests;
        p->opts->explore = policy->explore;
        p->opts->parallel_requests = p->dynamic_started
            ? MPMIN(policy->max_requests, p->num_requests) : policy->max_requests;
        p->lane_limit = limited ? MPMIN(p->lane_limit, p->opts->parallel_requests)
                                : p->opts->parallel_requests;
        p->selected_requests = MPMIN(p->selected_requests, p->lane_limit);
        p->controller = (struct mp_curl_controller){0};
        p->checked_history[0] = p->checked_history[1] = false;
    }
    select_measured_stream(p);
    use_file_bitrate(p);
    if (p->dynamic_started && !p->long_request) {
        // Keep the prefetched ranges and sockets, but measure playback
        // from takeover. The old film's buffer was not this one's.
        p->startup = true;
        p->startup_ns = mp_time_ns();
        p->building_reserve = p->ctx->media_bitrate > 0;
        restore_samples(p, film_version(p));
        reset_phase(p, p->startup_ns);
        fill_dynamic(p);
    }
}

static int curl_control(struct stream *s, int cmd, void *arg)
{
    struct priv *p = s->priv;
    switch (cmd) {
    case STREAM_CTRL_JUMP:
        p->jump++;
        // The film may have been taken over since the last read.
        mp_mutex_lock(&p->mtx);
        s->distant = p->distant;
        mp_mutex_unlock(&p->mtx);
        return STREAM_OK;
    case STREAM_CTRL_SET_FILE_BITRATE: {
        struct file_rate file = {p, *(double *)arg};
        mp_dispatch_run(p->ctx->dispatch, set_file_bitrate, &file);
        return STREAM_OK;
    }
    case STREAM_CTRL_PROMOTE:
        mp_dispatch_run(p->ctx->dispatch, promote_stream, p);
        return STREAM_OK;
    case STREAM_CTRL_GET_METADATA: {
        mp_mutex_lock(&p->mtx);
        struct mp_tags *tags = mp_icy_get_metadata(p->icy, s);
        mp_mutex_unlock(&p->mtx);
        if (!tags)
            break;
        *(struct mp_tags **)arg = tags;
        return STREAM_OK;
    }
    }
    return STREAM_UNSUPPORTED;
}

static void curl_close(struct stream *s);

static void priv_destructor(void *ptr)
{
    struct priv *p = ptr;
    curl_close(p->s);
    if (p->headers)
        curl_slist_free_all(p->headers);
    talloc_free(p->url);
    talloc_free(p->redirect);
    talloc_free(p->probe_mime_type);
    talloc_free(p->probe_effective_url);
    talloc_free(p->server_filename);
    talloc_free(p->validator);
    talloc_free(p->opening);
    mp_mutex_destroy(&p->mtx);
    mp_cond_destroy(&p->cond);
}

static void curl_close(struct stream *s)
{
    struct priv *p = s->priv;
    if (!p)
        return;
    if (s->cancel)
        mp_cancel_set_cb(s->cancel, NULL, NULL);
    if (p->curl)
        mp_dispatch_run(p->ctx->dispatch, remove_stream, p);
}

static bool init_primary(struct priv *p)
{
    p->headers = build_header_list(p, true);
    p->primary_ref = (struct curl_handle_ref) {
        .kind = CURL_HANDLE_PRIMARY,
        .p = p,
    };
    p->curl = setup_curl(&p->primary_ref);
    return p->curl != NULL;
}

static int curl_open(stream_t *s, const struct stream_open_args *args)
{
    if (s->mode != STREAM_READ)
        return STREAM_UNSUPPORTED;
    if (!s->global || !s->global->curl) {
        MP_ERR(s, "curl backend not initialized\n");
        return STREAM_ERROR;
    }

    struct curl_opts *opts = mp_get_config_group(s, s->global, &curl_conf);
    // The fallback backend cannot enforce a direct connection restriction.
    if (!opts->enabled && opts->allow_home)
        return STREAM_NO_MATCH;
    if (curl_failed(s->global->curl, s->log, MSGL_ERR))
        return opts->allow_home ? STREAM_NO_MATCH : STREAM_ERROR;

    struct priv *p = talloc_zero(s, struct priv);
    s->priv = p;
    talloc_set_destructor(p, priv_destructor);

    p->log = s->log;
    p->global = s->global;
    p->ctx = s->global->curl;
    p->s = s;
    p->main_playback = (args->flags & STREAM_MAIN_PLAYBACK) && !args->special_arg;
    if (p->main_playback) {
        struct MPOpts *mpopts = mp_get_config_group(NULL, s->global, &mp_opt_root);
        struct m_rel_time start = mpopts->play_start;
        p->resuming = (start.type == REL_TIME_ABSOLUTE && start.pos > 10) ||
            (start.type == REL_TIME_PERCENT && start.pos > 1);
        talloc_free(mpopts);
    }
    p->opts = talloc_steal(p, opts);
    p->net_opts = mp_get_config_group(p, s->global, &mp_network_conf);
    p->url = talloc_strdup(NULL, s->url);
    p->scheme = curl_scheme_lookup(bstr0(p->url));
    canonical_origin(p->url, p->origin, sizeof(p->origin));
    // Only supported URLs are supposed to reach here.
    mp_assert(p->scheme);
    p->content_size = -1;
    // No packets are cached before the first read. Only the loan is a limit.
    s->cache_room = p->cache_room = SIZE_MAX;
    p->icy = mp_icy_new(p);
    if (args->special_arg) {
        const struct curl_open_args *oa = args->special_arg;
        // Every nested open (including crypto+http) starts a new primary
        // request. Scope its credentials to the URL the caller supplied,
        // never the effective URL of a redirected playlist. Keep the
        // stripped options for retries, link refreshes and range handles.
        char origin[512];
        const char *root = oa->reader->filename;
        if (!root || !canonical_origin(root, origin, sizeof(origin)) ||
            strcmp(origin, p->origin))
        {
            p->foreign_nested = true;
            p->net_opts = talloc_dup(p, p->net_opts);
            p->net_opts->tls_cert_file = p->net_opts->tls_key_file = NULL;
            p->net_opts->cookies_enabled = false;
        }
    }
    // Opening a cookie file can itself use stream I/O. Keep it off the
    // worker that would have to serve that I/O.
    const char *file = p->net_opts->cookies_file;
    if (p->net_opts->cookies_enabled && file && file[0]) {
        char *path = mp_get_user_path(p, p->global, file);
        p->cookies = stream_read_file2(path, p,
            STREAM_READ_FILE_FLAGS_DEFAULT & ~STREAM_LOCAL_FS_ONLY, p->global, 1000000);
        talloc_free(path);
    }

    if (args->special_arg) {
        const struct curl_open_args *oa = args->special_arg;
        s->reader = oa->reader;
        p->nested = true;
        p->confirming_outage = s->reader->failed_segment != NULL;
        if (oa->offset > 0) {
            p->start_offset = oa->offset;
            p->request_start = oa->offset;
        }
        if (oa->end_offset > 0)
            p->request_end = oa->end_offset;
    }

    mp_mutex_init(&p->mtx);
    mp_cond_init(&p->cond);
    atomic_init(&p->aborted, false);
    if (s->cancel)
        mp_cancel_set_cb(s->cancel, on_cancel, p);

    mp_dispatch_run(p->ctx->dispatch, add_stream, p);

    mp_mutex_lock(&p->mtx);
    while (!p->probed && !atomic_load_explicit(&p->aborted, memory_order_relaxed)) {
        if (!wait_for_io(p)) {
            mp_mutex_unlock(&p->mtx);
            return STREAM_ERROR;
        }
    }
    int error = p->stream_error;
    mp_mutex_unlock(&p->mtx);

    // Cancellation can wake us before any probe results have been published.
    if (atomic_load(&p->aborted))
        return STREAM_ERROR;
    // libcurl may have failed while the request was in flight.
    if (opts->allow_home && !p->stream_ok && curl_failed(s->global->curl, s->log, MSGL_ERR))
        return STREAM_NO_MATCH;
    if (!p->stream_ok)
        return error == MPV_ERROR_NETWORK ? STREAM_NETWORK_ERROR : STREAM_ERROR;

    s->mime_type = talloc_strdup(s, p->probe_mime_type);
    s->server_filename = talloc_strdup(s, p->server_filename);
    s->effective_url = talloc_strdup(s, p->probe_effective_url);

    s->seekable = p->seekable;
    s->is_network = true;
    s->streaming = true;
    s->fast_skip = true;
    s->fill_buffer = curl_fill_buffer;
    s->seek = p->seekable ? curl_seek : NULL;
    s->get_size = curl_get_size;
    s->control = curl_control;
    s->close = curl_close;
    s->pos = p->read_pos = p->start_offset;

    return STREAM_OK;
}

static bool curl_has_proto(bstr scheme)
{
    mp_exec_once(&capabilities_once, query_capabilities);
    return bstr_in_list0(scheme, (char **)supported_protocols);
}

static char **curl_get_protocols(void)
{
    int num = 0;
    char **protocols = NULL;
    for (int i = 0; i < MP_ARRAY_SIZE(curl_schemes); i++) {
        bstr scheme = curl_schemes[i];
        if (curl_has_proto(scheme))
            MP_TARRAY_APPEND(NULL, protocols, num, bstrdup0(protocols, scheme));
    }
    MP_TARRAY_APPEND(NULL, protocols, num, NULL);
    return protocols;
}

const stream_info_t stream_info_curl = {
    .name = "curl",
    .open2 = curl_open,
    .get_protocols = curl_get_protocols,
    .stream_origin = STREAM_ORIGIN_NET,
};

// FFmpeg AVIOContext implementation
// Allows demuxers to use our stream_curl in nested io and sub-demuxers. This
// should route all traffic through our implementation.

struct curl_avio_cookie {
    const AVClass *av_class;
    struct stream *stream;
    struct mp_cancel *cancel;
    const char *location; // final URL after redirects, exposed via the "location" opt
    AVIOContext *transport;
};

static const AVClass curl_avio_cookie_class = {
    .class_name = "mpv_curl_avio",
    .item_name  = av_default_item_name,
    .option     = (const AVOption[]) {
        {"location", "The actual location of the data received",
         offsetof(struct curl_avio_cookie, location),
         AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, AV_OPT_FLAG_DECODING_PARAM},
        {0}
    },
    .version = LIBAVUTIL_VERSION_INT,
};

static void *curl_avio_child_next(void *obj, void *prev)
{
    AVIOContext *pb = obj;
    return prev ? NULL : pb->opaque; // the cookie
}

static const AVClass curl_avio_class = {
    .class_name = "mpv_curl_avio",
    .item_name  = av_default_item_name,
    .child_next = curl_avio_child_next,
    .version    = LIBAVUTIL_VERSION_INT,
};

static bool is_protocol_allowed(struct mp_log *log, bstr scheme,
                                const char *whitelist, const char *blacklist)
{
    // `scheme` is required to be wrapped null-terminated string literal.
    // This is UB otherwise, see curl_schemes.
    mp_assert(scheme.len && scheme.start[scheme.len] == '\0');
    if (whitelist && av_match_list(scheme.start, whitelist, ',') <= 0) {
        mp_err(log, "Protocol '%.*s' not on whitelist '%s'!\n", BSTR_P(scheme), whitelist);
        return false;
    }
    if (blacklist && av_match_list(scheme.start, blacklist, ',') > 0) {
        mp_err(log, "Protocol '%.*s' on blacklist '%s'!\n", BSTR_P(scheme), blacklist);
        return false;
    }
    return true;
}

static int curl_avio_read(void *opaque, uint8_t *buf, int size)
{
    struct curl_avio_cookie *c = opaque;
    int ret = stream_read_partial(c->stream, buf, size);
    if (ret > 0)
        return ret;
    if (c->stream->read_error) {
        c->stream->reader->nested_error = c->stream->read_error;
        return AVERROR(EIO);
    }
    return AVERROR_EOF;
}

static int64_t curl_avio_seek(void *opaque, int64_t pos, int whence)
{
    struct curl_avio_cookie *c = opaque;
    if (whence == AVSEEK_SIZE) {
        int64_t end = stream_get_size(c->stream);
        return end >= 0 ? end : AVERROR(ENOSYS);
    }
    if (whence == SEEK_END) {
        int64_t end = stream_get_size(c->stream);
        if (end < 0)
            return AVERROR(EINVAL);
        pos += end;
    } else if (whence == SEEK_CUR) {
        pos += stream_tell(c->stream);
    } else if (whence != SEEK_SET) {
        return AVERROR(EINVAL);
    }
    if (pos < 0)
        return AVERROR(EINVAL);
    if (!stream_seek(c->stream, pos))
        return AVERROR(EIO);
    return pos;
}

static int open_curl_transport(struct demuxer *demuxer, AVIOContext **pb_out,
                               void **cookie_out, const char *url, int flags,
                               AVDictionary **options,
                               const char *whitelist, const char *blacklist)
{
    *pb_out = NULL;
    *cookie_out = NULL;

    if (flags & AVIO_FLAG_WRITE)
        return AVERROR(ENOSYS);

    // Check protocol early, to return ENOSYS and allow lavf to fallback.
    const bstr *cs = curl_scheme_lookup(bstr0(url));
    if (!cs || !curl_has_proto(*cs))
        return AVERROR(ENOSYS);

    struct curl_opts *opts = mp_get_config_group(NULL, demuxer->global, &curl_conf);
    bool allow_home = opts->allow_home;
    bool enabled = opts->enabled || !allow_home;
    talloc_free(opts);
    if (!enabled)
        return AVERROR(ENOSYS);

    // The context is required to be initialized in global.
    mp_require(demuxer->global && demuxer->global->curl);
    if (curl_failed(demuxer->global->curl, demuxer->log, MSGL_V))
        return allow_home ? AVERROR(ENOSYS) : AVERROR(EIO);

    struct curl_open_args oa = { .reader = demuxer };
    if (options && *options) {
        AVDictionaryEntry *e;
        // lavf's http demuxer exposes initial/final byte offsets as AVOptions
        // Some demuxers, like lavf/hls.c assume it is always available, even for
        // custom IO... Add support for this.
        if ((e = av_dict_get(*options, "offset", NULL, 0)))
            oa.offset = strtoll(e->value, NULL, 10);
        if ((e = av_dict_get(*options, "end_offset", NULL, 0)))
            oa.end_offset = strtoll(e->value, NULL, 10);
    }
    // Nothing would be requested, and curl_open() waits for an answer.
    if (oa.offset < 0 || (oa.end_offset > 0 && oa.offset >= oa.end_offset))
        return AVERROR(EINVAL);

    if (!is_protocol_allowed(demuxer->log, *cs, whitelist, blacklist))
        return AVERROR(EINVAL);

    // Each nested stream gets its own mp_cancel slaved to the main demuxer,
    // so the http backend can install its own wake-up callback without
    // clobbering the top-level stream or any sibling nested stream.
    struct mp_cancel *cancel = mp_cancel_new(NULL);
    mp_cancel_set_parent(cancel, demuxer->cancel);

    struct stream_open_args args = {
        .global = demuxer->global,
        .cancel = cancel,
        .url = url,
        .flags = STREAM_READ | (demuxer->stream_origin & STREAM_ORIGIN_MASK),
        .sinfo = &stream_info_curl,
        .special_arg = &oa,
    };

    struct stream *s = NULL;
    int r = stream_create_with_args(&args, &s);
    // Let lavf skip a missing rendition or an isolated bad segment.
    // After spending the retry budget once, the next open probes the
    // server without another wait. A second network failure ends the read.
    if (!demux_read_interrupted(demuxer)) {
        if (r != STREAM_NETWORK_ERROR) {
            // A live playlist reload can come between attempts at the
            // same segment. Only receiving media ends that outage.
            if (s && !bstr_case_endswith(bstr0(s->mime_type), bstr0("mpegurl")) &&
                !bstr_case_endswith(bstr_splice(bstr0(url), 0, strcspn(url, "?#")), bstr0(".m3u8")))
                TA_FREEP(&demuxer->failed_segment);
        } else if (!demuxer->failed_segment) {
            demuxer->failed_segment = talloc_strdup(demuxer, url);
            demuxer->failed_offset = oa.offset;
        } else if (strcmp(demuxer->failed_segment, url) || demuxer->failed_offset != oa.offset) {
            demuxer->nested_error = MPV_ERROR_NETWORK;
        }
    }
    if (r != STREAM_OK || !s) {
        talloc_free(cancel);
        return AVERROR(EIO);
    }

    struct curl_avio_cookie *c = talloc_zero(NULL, struct curl_avio_cookie);
    c->av_class = &curl_avio_cookie_class;
    c->stream = s;
    c->cancel = cancel;
    c->location = s->effective_url ? s->effective_url : s->url;

    void *buffer = av_malloc(64 * 1024);
    if (!buffer) {
        free_stream(s);
        talloc_free(cancel);
        talloc_free(c);
        return AVERROR(ENOMEM);
    }

    AVIOContext *pb = avio_alloc_context(buffer, 64 * 1024, 0, c,
                                         curl_avio_read, NULL,
                                         s->seekable ? curl_avio_seek : NULL);
    if (!pb) {
        av_free(buffer);
        free_stream(s);
        talloc_free(cancel);
        talloc_free(c);
        return AVERROR(ENOMEM);
    }
    pb->seekable = s->seekable ? AVIO_SEEKABLE_NORMAL : 0;
    pb->av_class = &curl_avio_class;
    pb->pos = oa.offset;

    *pb_out = pb;
    *cookie_out = c;
    return 0;
}

static void close_curl_transport(AVIOContext *pb, struct curl_avio_cookie *c)
{
    av_freep(&pb->buffer);
    avio_context_free(&pb);
    free_stream(c->stream);
    talloc_free(c->cancel);
    talloc_free(c);
}

// Open a `crypto+...` URL by opening the inner URL with curl and layering
// AES-128-CBC decryption on top using the `key`/`iv` hex strings from the
// AVDictionary. Returns AVERROR(ENOSYS) when curl can't handle the inner or
//the AES options are missing.
static int open_curl_crypto(struct demuxer *demuxer, AVIOContext **pb_out,
                            void **cookie_out, const char *inner_url,
                            int flags, AVDictionary **options,
                            const char *whitelist, const char *blacklist)
{
    if (flags & AVIO_FLAG_WRITE)
        return AVERROR(ENOSYS);
    if (!options || !*options)
        return AVERROR(ENOSYS);

    AVDictionaryEntry *key_e = av_dict_get(*options, "key", NULL, 0);
    AVDictionaryEntry *iv_e = av_dict_get(*options, "iv", NULL, 0);
    if (!key_e || !iv_e)
        return AVERROR(ENOSYS);

    void *tmp = talloc_new(NULL);
    AVIOContext *transport = NULL;
    void *cookie = NULL;
    AVIOContext *wrapper = NULL;

    bstr key = {0}, iv = {0};
    bstr_decode_hex(tmp, bstr0(key_e->value), &key);
    bstr_decode_hex(tmp, bstr0(iv_e->value), &iv);

    int r = open_curl_transport(demuxer, &transport, &cookie, inner_url, flags,
                                options, whitelist, blacklist);
    if (r < 0)
        goto done;

    r = mp_avio_crypto_open(&wrapper, transport, key, iv);
    if (r < 0) {
        MP_ERR(demuxer, "Failed to set up crypto stream: %s\n", av_err2str(r));
        close_curl_transport(transport, cookie);
        goto done;
    }

    // Consume from the dict so demuxer-side mp_avdict_print_unset stays quiet.
    av_dict_set(options, "key", NULL, 0);
    av_dict_set(options, "iv", NULL, 0);

    ((struct curl_avio_cookie *)cookie)->transport = transport;
    *pb_out = wrapper;
    *cookie_out = cookie;

done:
    talloc_free(tmp);
    return r;
}

int mp_curl_avio_open(struct demuxer *demuxer, AVIOContext **pb_out,
                      void **cookie_out, const char *url, int flags,
                      AVDictionary **options,
                      const char *whitelist, const char *blacklist)
{
    *pb_out = NULL;
    *cookie_out = NULL;

    if (flags & AVIO_FLAG_WRITE)
        return AVERROR(ENOSYS);

    // Nested IO plumbs whitelist/blacklist through the AVDictionary, use that
    // if set, same as FFmpeg's implementation.
    if (options && *options) {
        AVDictionaryEntry *e;
        if ((e = av_dict_get(*options, "protocol_whitelist", NULL, 0)))
            whitelist = e->value;
        if ((e = av_dict_get(*options, "protocol_blacklist", NULL, 0)))
            blacklist = e->value;
    }

    bstr rest = bstr0(url);
    if (bstr_eatstart0(&rest, "crypto+") || bstr_eatstart0(&rest, "crypto:")) {
        if (!is_protocol_allowed(demuxer->log, (bstr)bstr0_lit("crypto"), whitelist, blacklist))
            return AVERROR(EINVAL);
        return open_curl_crypto(demuxer, pb_out, cookie_out, rest.start,
                                flags, options, whitelist, blacklist);
    }

    return open_curl_transport(demuxer, pb_out, cookie_out, url, flags,
                               options, whitelist, blacklist);
}

void mp_curl_avio_close(AVIOContext *pb, void *cookie)
{
    struct curl_avio_cookie *c = cookie;
    if (!c)
        return;

    AVIOContext *transport = c->transport;
    if (transport) {
        mp_avio_crypto_close(&pb);
    } else {
        transport = pb;
    }
    close_curl_transport(transport, c);
}
