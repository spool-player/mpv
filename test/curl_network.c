// Test process only. Change the source address of new loopback connections
// without touching the host's routes or disturbing already connected sockets.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <time.h>

static atomic_int suspended;

void simulate_sleep(void)
{
    atomic_fetch_add(&suspended, 3600);
}

int clock_gettime(clockid_t clock, struct timespec *ts)
{
    int (*real_clock)(clockid_t, struct timespec *) = dlsym(RTLD_NEXT, "clock_gettime");
    int result = real_clock(clock, ts);
    if (!result && clock == CLOCK_BOOTTIME)
        ts->tv_sec += atomic_load(&suspended);
    return result;
}

static atomic_int remaining = -1;

void switch_after(int connections)
{
    atomic_store(&remaining, connections);
}

int connect(int fd, const struct sockaddr *dest, socklen_t len)
{
    int (*real_connect)(int, const struct sockaddr *, socklen_t) =
        dlsym(RTLD_NEXT, "connect");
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
