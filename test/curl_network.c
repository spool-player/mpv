// Test process only. Change the source address of new loopback connections
// without touching the host's routes or disturbing already connected sockets.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static atomic_int suspended;

void simulate_sleep(void)
{
    atomic_fetch_add(&suspended, 3600);
}

int clock_gettime(clockid_t clock, struct timespec *ts)
{
    // ASan reads the clock inside malloc, where dlsym may not allocate.
    int result = syscall(SYS_clock_gettime, clock, ts);
    if (!result && clock == CLOCK_BOOTTIME)
        ts->tv_sec += atomic_load(&suspended);
    return result;
}

static atomic_int held, connect_seconds;

static int on_curl_thread(void)
{
    char name[16] = "";
    prctl(PR_GET_NAME, name);
    return strstr(name, "curl") != NULL;
}

// The next wait of the network thread ends this much too late.
void hold_network_thread(int seconds)
{
    atomic_store(&held, seconds);
}

// Every connect of the network thread takes this long.
void hold_each_connect(int seconds)
{
    atomic_store(&connect_seconds, seconds);
}

int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    int (*real_poll)(struct pollfd *, nfds_t, int) = dlsym(RTLD_NEXT, "poll");
    int result = real_poll(fds, count, timeout);
    if (atomic_load(&held) && on_curl_thread())
        sleep(atomic_exchange(&held, 0));
    return result;
}

static atomic_int udp_limit, no_batching, limited;

int udp_sockets_limited(void)
{
    return atomic_load(&limited);
}

void limit_udp(int bytes, int refuse_batching)
{
    atomic_store(&udp_limit, bytes);
    atomic_store(&no_batching, refuse_batching);
}

int setsockopt(int fd, int level, int name, const void *value, socklen_t len)
{
    int (*real_setsockopt)(int, int, int, const void *, socklen_t) =
        dlsym(RTLD_NEXT, "setsockopt");
    int type = 0, limit = atomic_load(&udp_limit);
    socklen_t size = sizeof(type);
    if (level == IPPROTO_UDP && name == 104 && atomic_load(&no_batching)) {
        errno = ENOPROTOOPT;
        return -1;
    }
    if (limit && level == SOL_SOCKET && name == SO_RCVBUF && *(const int *)value > limit &&
        !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) && type == SOCK_DGRAM)
    {
        value = &limit;
        atomic_fetch_add(&limited, 1);
    }
    return real_setsockopt(fd, level, name, value, len);
}

static atomic_int remaining = -1;

void switch_after(int connections)
{
    atomic_store(&remaining, connections);
}

static atomic_int lost_after = -1, lost_port, lose, lost;

// The first packets of some connections get lost: after this many others they
// go to a port that never answers.
void lose_connects(int others, int port, int count)
{
    atomic_store(&lost_port, port);
    atomic_store(&lose, count);
    atomic_store(&lost, 0);
    atomic_store(&lost_after, others);
}

int connects_lost(void)
{
    return atomic_load(&lost);
}

int connect(int fd, const struct sockaddr *dest, socklen_t len)
{
    int (*real_connect)(int, const struct sockaddr *, socklen_t) =
        dlsym(RTLD_NEXT, "connect");
    if (dest && dest->sa_family == AF_INET && on_curl_thread() && atomic_load(&lost_after) >= 0) {
        int others = atomic_load(&lost_after);
        if (others)
            atomic_store(&lost_after, others - 1);
        if (!others && atomic_load(&lost) < atomic_load(&lose)) {
            atomic_fetch_add(&lost, 1);
            struct sockaddr_in addr = *(const struct sockaddr_in *)dest;
            addr.sin_port = htons(atomic_load(&lost_port));
            return real_connect(fd, (struct sockaddr *)&addr, sizeof(addr));
        }
    }
    if (atomic_load(&connect_seconds) && on_curl_thread())
        sleep(atomic_load(&connect_seconds));
    if (dest && dest->sa_family == AF_INET &&
        ((const struct sockaddr_in *)dest)->sin_addr.s_addr == htonl(INADDR_LOOPBACK))
    {
        if (atomic_load(&remaining) == 0) {
            struct sockaddr_in addr = {
                .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK + 1),
            };
            if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
                return -1;
        } else if (atomic_load(&remaining) > 0) {
            atomic_fetch_sub(&remaining, 1);
        }
    }
    return real_connect(fd, dest, len);
}
