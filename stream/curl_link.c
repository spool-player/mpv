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

#include <stddef.h>

#include "config.h"

#if defined(_WIN32)
#include <winsock2.h>
// Winsock types must precede the extension headers.
#include <mstcpip.h>
#include <ws2tcpip.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#if HAVE_PR_SET_TIMERSLACK
#include <sys/prctl.h>
#endif

#include "common/common.h"
#include "curl_link.h"
#include "misc/thread_tools.h"
#include "osdep/timer.h"

#if defined(__linux__)
// The kernel's layout. libc and old cross SDKs may know only a prefix of it,
// and an old kernel fills only a prefix, so every field is length-checked.
struct linux_tcp_info {
    uint8_t flags[8];
    uint32_t rto, ato, snd_mss, rcv_mss;
    uint32_t unacked, sacked, lost, retrans, fackets;
    uint32_t last_data_sent, last_ack_sent, last_data_recv, last_ack_recv;
    uint32_t pmtu, rcv_ssthresh, rtt, rttvar, snd_ssthresh, snd_cwnd, advmss, reordering;
    uint32_t rcv_rtt, rcv_space, total_retrans;
    uint64_t pacing_rate, max_pacing_rate, bytes_acked, bytes_received; // 4.1
    uint32_t segs_out, segs_in; // 4.2
    uint32_t notsent_bytes, min_rtt, data_segs_in, data_segs_out; // 4.6
    uint64_t delivery_rate, busy_time, rwnd_limited, sndbuf_limited;
    uint32_t delivered, delivered_ce;
    uint64_t bytes_sent, bytes_retrans;
    uint32_t dsack_dups, reord_seen, rcv_ooopack; // 5.4
    uint32_t snd_wnd, rcv_wnd; // 6.2
};
static_assert(offsetof(struct linux_tcp_info, bytes_received) == 128, "");
static_assert(offsetof(struct linux_tcp_info, rcv_wnd) == 232, "");
#endif

// One system call. The rest of mp_curl_read_tcp() is not worth repeating
// every hundred microseconds.
static void read_tcp_info(curl_socket_t fd, struct mp_curl_tcp_state *s)
{
    struct mp_curl_link_reading *r = &s->link;
#if defined(__linux__) && defined(TCP_INFO)
    struct linux_tcp_info tcp = {0};
    socklen_t len = sizeof(tcp);
    if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &tcp, &len))
        return;
#define HAS(field) (len >= offsetof(struct linux_tcp_info, field) + sizeof(tcp.field))
    if (!HAS(rcv_space))
        return;
    s->rtt_us = tcp.rtt;
    s->read_space = tcp.rcv_space;
    // Zero is what a socket says before it knows.
    if (tcp.rcv_mss)
        r->mss = tcp.rcv_mss;
    if (tcp.rcv_ssthresh)
        r->window_cap = tcp.rcv_ssthresh;
    if (tcp.advmss)
        r->adv_mss = tcp.advmss;
    if (tcp.rcv_rtt)
        r->delay_us = tcp.rcv_rtt;
    // We send only requests, so this stays what the handshake measured.
    if (tcp.rtt)
        r->base_delay_us = tcp.rtt;
    if (HAS(bytes_received))
        s->received = tcp.bytes_received;
    if (HAS(segs_in))
        r->segments = tcp.segs_in;
    if (HAS(data_segs_in)) {
        r->segments = tcp.data_segs_in;
        if (tcp.min_rtt && tcp.min_rtt != UINT32_MAX)
            r->base_delay_us = tcp.min_rtt;
    }
    // Before the first data this counts from the start of the machine.
    if (s->received > 0 || r->segments > 0)
        r->idle_ms = tcp.last_data_recv;
    if (HAS(rcv_ooopack))
        r->out_of_order = tcp.rcv_ooopack;
    if (HAS(rcv_wnd))
        r->window = tcp.rcv_wnd;
#undef HAS
#elif defined(__APPLE__) && defined(TCP_CONNECTION_INFO)
    struct tcp_connection_info tcp = {0};
    socklen_t len = sizeof(tcp);
    if (getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &tcp, &len))
        return;
    // tcpi_rxbytes also counts what came twice or past a hole, so it does not
    // tell how much arrived in order.
    r->segments = tcp.tcpi_rxpackets;
    // Zero is what a socket says before it knows. Later a full one means it.
    if (tcp.tcpi_maxseg)
        r->mss = tcp.tcpi_maxseg;
    if (tcp.tcpi_rcv_wnd || tcp.tcpi_rxpackets)
        r->window = tcp.tcpi_rcv_wnd;
    r->out_of_order = tcp.tcpi_rxoutoforderbytes;
    // Whole milliseconds, rounded down: zero is no reading. This average also
    // holds the queue, so the caller keeps the least of them.
    if (tcp.tcpi_srtt) {
        s->rtt_us = tcp.tcpi_srtt * INT64_C(1000);
        r->base_delay_us = s->rtt_us;
    }
#elif defined(_WIN32)
#ifndef SIO_TCP_INFO
#error "Windows headers hide SIO_TCP_INFO: NTDDI_VERSION must be at least 0x0A000003"
#endif
    ULONG version = 0;
    TCP_INFO_v0 tcp = {0};
    DWORD returned = 0;
    if (WSAIoctl(fd, SIO_TCP_INFO, &version, sizeof(version), &tcp, sizeof(tcp),
                 &returned, NULL, NULL) || returned < sizeof(tcp))
        return;
    if (tcp.RttUs && tcp.RttUs != UINT32_MAX)
        s->rtt_us = tcp.RttUs;
    s->received = tcp.BytesIn;
    if (tcp.Mss)
        r->mss = tcp.Mss;
    if (tcp.RcvWnd || tcp.BytesIn)
        r->window = tcp.RcvWnd;
    if (tcp.RcvBuf)
        r->rcvbuf = tcp.RcvBuf;
    r->out_of_order = tcp.BytesReordered;
    if (tcp.MinRttUs && tcp.MinRttUs != UINT32_MAX)
        r->base_delay_us = tcp.MinRttUs;
#endif
}

void mp_curl_clear_tcp_state(struct mp_curl_tcp_state *s)
{
    *s = (struct mp_curl_tcp_state){
        .link = {
            .bytes = -1, .unread = -1, .segments = -1, .mss = -1,
            .window = -1, .window_cap = -1, .adv_mss = -1, .rcvbuf = -1,
            .delay_us = -1, .base_delay_us = -1, .out_of_order = -1, .idle_ms = -1,
        },
        .received = -1, .rtt_us = -1,
    };
}

void mp_curl_read_tcp(curl_socket_t fd, struct mp_curl_tcp_state *s)
{
#if defined(__APPLE__)
    int64_t least = s->link.base_delay_us;
#endif
    mp_curl_clear_tcp_state(s);
    int rcvbuf;
#if defined(_WIN32)
    int len = sizeof(rcvbuf);
#else
    socklen_t len = sizeof(rcvbuf);
#endif
    if (!getsockopt(fd, SOL_SOCKET, SO_RCVBUF, (void *)&rcvbuf, &len))
        s->link.rcvbuf = rcvbuf;
    read_tcp_info(fd, s);
#if defined(__APPLE__)
    if (least > 0 && (s->link.base_delay_us < 0 || s->link.base_delay_us > least))
        s->link.base_delay_us = least;
#endif
#if defined(_WIN32)
    u_long unread = 0;
    if (!ioctlsocket(fd, FIONREAD, &unread))
        s->link.unread = unread;
#else
    int unread = 0;
    if (!ioctl(fd, FIONREAD, &unread))
        s->link.unread = unread;
#endif
}

#define TRACE_NS MP_TIME_MS_TO_NS(50)
#define TRACE_POLL_NS MP_TIME_US_TO_NS(100)

// A sleep of 100 us must not be rounded up to the usual 50 us of slack. The
// calling thread belongs to a pool, so put back what it had.
static int set_timer_slack(int slack)
{
#if HAVE_PR_SET_TIMERSLACK
    int previous = prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0);
    prctl(PR_SET_TIMERSLACK, (unsigned long)MPMAX(1, slack), 0, 0, 0);
    return previous;
#else
    return 0;
#endif
}

static bool look(mp_mutex *lock, const curl_socket_t *fd, struct mp_cancel *cancel,
                 struct mp_curl_tcp_state *s)
{
    mp_curl_clear_tcp_state(s);
    if (mp_cancel_test(cancel))
        return false;
    mp_mutex_lock(lock);
    if (*fd != CURL_SOCKET_BAD)
        read_tcp_info(*fd, s);
    mp_mutex_unlock(lock);
    return s->link.segments >= 0;
}

bool mp_curl_trace_socket(mp_mutex *lock, const curl_socket_t *fd,
                          struct mp_cancel *cancel, struct mp_curl_arrivals *out)
{
    struct mp_curl_tcp_state s;
    int slack = set_timer_slack(1);

    // Packets sent back to back leave the narrowest link at its own pace,
    // and a sender that is slower than the link sends that way only after a
    // pause. So wait for data that ends one, unless data never pauses.
    int64_t begun = mp_time_ns(), now = begun, changed = begun;
    bool ok = look(lock, fd, cancel, &s);
    int64_t seen = s.link.segments;
    while (ok && now - begun < MP_TIME_MS_TO_NS(800)) {
        mp_sleep_ns(MP_TIME_MS_TO_NS(1));
        now = mp_time_ns();
        ok = look(lock, fd, cancel, &s);
        if (s.link.segments == seen)
            continue;
        if (now - changed >= MP_TIME_MS_TO_NS(15) || now - begun >= MP_TIME_MS_TO_NS(40))
            break;
        seen = s.link.segments;
        changed = now;
    }

    *out = (struct mp_curl_arrivals){
        .t_us = now / 1000, .mss = s.link.mss, .out_of_order = -1, .count = 1,
    };
    int64_t first = seen = s.link.segments;
    int64_t holes = s.link.out_of_order;
    int64_t start = now;
    while (ok && now - start < TRACE_NS) {
        mp_sleep_ns(TRACE_POLL_NS);
        ok = look(lock, fd, cancel, &s);
        now = mp_time_ns();
        out->looks++;
        // Segments, not bytes: the byte count stands still behind a hole and
        // jumps when a retransmission fills it.
        if (!ok || s.link.segments == seen)
            continue;
        seen = s.link.segments;
        if (out->count < MP_CURL_MAX_ARRIVALS) {
            out->us[out->count] = (now - start) / 1000;
            out->segments[out->count++] = seen - first;
        }
    }
    if (ok) {
        out->duration_us = (now - start) / 1000;
        out->mss = s.link.mss;
        if (holes >= 0)
            out->out_of_order = s.link.out_of_order - holes;
    }
    set_timer_slack(slack);
    return ok;
}

bool mp_curl_probe_address(struct sockaddr *local, const struct sockaddr *peer, unsigned length,
                           struct mp_cancel *cancel, struct mp_curl_connect_probe *out)
{
    int type = SOCK_STREAM;
#ifdef SOCK_CLOEXEC
    type |= SOCK_CLOEXEC;
#endif
    curl_socket_t fd = socket(peer->sa_family, type, IPPROTO_TCP);
    if (fd == CURL_SOCKET_BAD)
        return false;
#if defined(_WIN32)
    u_long nonblocking = 1;
    bool ok = !ioctlsocket(fd, FIONBIO, &nonblocking);
#else
#ifndef SOCK_CLOEXEC
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    bool ok = fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
#endif
    // From the same address, or it may leave through another network.
    if (local->sa_family == AF_INET6) {
        ((struct sockaddr_in6 *)local)->sin6_port = 0;
    } else {
        ((struct sockaddr_in *)local)->sin_port = 0;
    }
    ok = ok && !bind(fd, local, length);
    int64_t start = mp_time_ns(), limit = start + MP_TIME_S_TO_NS(3);
    *out = (struct mp_curl_connect_probe){.t_us = start / 1000, .delay_us = -1};
    if (ok && connect(fd, peer, length)) {
#if defined(_WIN32)
        bool pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
        bool pending = errno == EINPROGRESS;
#endif
        while (pending && ok) {
            int64_t now = mp_time_ns();
            if (now >= limit)
                break;
            int wait = (limit - now + 999999) / 1000000;
#if defined(_WIN32)
            // There is no descriptor for the cancel, so look at it often.
            WSAPOLLFD fds[] = {{.fd = fd, .events = POLLOUT}};
            if (WSAPoll(fds, 1, MPMIN(wait, 20)) < 0) {
                ok = false;
                break;
            }
#else
            struct pollfd fds[] = {
                {.fd = fd, .events = POLLOUT},
                {.fd = mp_cancel_get_fd(cancel), .events = POLLIN},
            };
            poll(fds, MP_ARRAY_SIZE(fds), wait);
#endif
            now = mp_time_ns();
            ok = !mp_cancel_test(cancel);
            if (!fds[0].revents)
                continue;
            int error = 0;
#if defined(_WIN32)
            int size = sizeof(error);
#else
            socklen_t size = sizeof(error);
#endif
            // A refusal may come from a firewall halfway.
            if (!getsockopt(fd, SOL_SOCKET, SO_ERROR, (void *)&error, &size) && !error)
                out->delay_us = (now - start) / 1000;
            break;
        }
    } else if (ok) {
        out->delay_us = (mp_time_ns() - start) / 1000;
    }
#if defined(_WIN32)
    closesocket(fd);
#else
    close(fd);
#endif
    return ok;
}
