#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <curl/curl.h>

#include "osdep/threads.h"

struct mp_cancel;
struct sockaddr;

// Why a connection has nothing arriving, as only the transport can know.
enum mp_curl_idle {
    MP_CURL_READING,
    MP_CURL_AWAITING_HEADERS,
    MP_CURL_GAP, // reading, but no body for a quarter of a second
    MP_CURL_PAUSED_FULL, // the reader has not made room
    MP_CURL_BETWEEN_REQUESTS,
    MP_CURL_PAUSED_HTTP2, // the same as PAUSED_FULL, one stream of several
    MP_CURL_CLOSED,
};

// One connection as its receiver sees it. Numbers only: what they say about
// the path is for the host to judge. -1 is a number this platform or kernel
// does not have.
struct mp_curl_link_reading {
    int64_t t_us; // mp_time clock
    int64_t bytes; // read from the socket so far
    int64_t unread; // arrived in order and not read yet
    int64_t segments; // data segments (Apple: also empty ones), in any order
    int64_t mss; // size of the segments that arrive
    int64_t window; // receive window last advertised
    int64_t window_cap; // what the kernel lets it grow to at the moment
    int64_t adv_mss; // largest segment we accept
    int64_t rcvbuf; // SO_RCVBUF
    int64_t delay_us; // round trip as arriving data shows it
    int64_t base_delay_us; // round trip of the handshake
    int64_t out_of_order; // segments (Windows, Apple: bytes) past a hole
    int64_t idle_ms; // since the last data segment
    enum mp_curl_idle idle_reason;
};

struct mp_curl_tcp_state {
    struct mp_curl_link_reading link; // without t_us, bytes and idle_reason
    int64_t received; // in-order bytes that arrived, -1 unavailable
    int64_t rtt_us; // the kernel's smoothed round trip, -1 unavailable
    int64_t read_space; // autotuner's estimate of bytes drained per round trip
};
void mp_curl_clear_tcp_state(struct mp_curl_tcp_state *state); // all unavailable
// *state holds the last reading of the same socket, or is cleared.
void mp_curl_read_tcp(curl_socket_t fd, struct mp_curl_tcp_state *state);

// When each segment arrived during a 50 ms look at one connection.
#define MP_CURL_MAX_ARRIVALS 512
struct mp_curl_arrivals {
    int64_t path; // of mp_curl_link
    int64_t t_us, duration_us, mss;
    int64_t out_of_order; // how many more by the end, -1 unavailable
    int looks; // an arrival is noticed up to duration_us / looks late
    int count;
    // Microseconds since t_us, segments since t_us. The first is 0, 0.
    int us[MP_CURL_MAX_ARRIVALS], segments[MP_CURL_MAX_ARRIVALS];
};
// Blocks for up to a second. The owner of the socket may close it meanwhile:
// it holds `lock` to set *fd to CURL_SOCKET_BAD first, which ends the look.
bool mp_curl_trace_socket(mp_mutex *lock, const curl_socket_t *fd,
                          struct mp_cancel *cancel, struct mp_curl_arrivals *out);

struct mp_curl_connect_probe {
    int64_t path; // of mp_curl_link
    int64_t t_us;
    int64_t delay_us; // -1: nothing came back within three seconds
};
// Times a bare TCP connect. False when it was cancelled or never sent, as from
// a local address that this machine no longer has. Changes the port of `local`.
bool mp_curl_probe_address(struct sockaddr *local, const struct sockaddr *peer, unsigned length,
                           struct mp_cancel *cancel, struct mp_curl_connect_probe *out);
