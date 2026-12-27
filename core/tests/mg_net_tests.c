/*
 * The network, tried on this machine's loopback.
 *
 * The C library's functions are called as an app's code calls them, by the
 * names it binds against (mg_bionic_find), with bionic's structures and
 * Linux's numbers; what they must answer is what Linux answers. Everything
 * goes to 127.0.0.1 or ::1 and back: nothing here needs a network beyond the
 * machine, and nothing here knows which host it runs on.
 *
 * The same file has the check a phone runs (mg_net_check_run, megler_net_check
 * in megler.h), which also goes out to the internet, and which the tests run
 * without that part.
 */
#include "mg_net_tests.h"

#include <stdio.h>

#include "../src/bionic/mg_bionic.h"
#include "../src/bionic/mg_fd.h"
#include "../src/bionic/mg_net.h"
#include "../src/mg_base.h"
#include "../src/host/mg_host.h"

static int t_checks, t_failed;
static mg_test_sink t_sink;
static void *t_sink_user;

static void say(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (t_sink) t_sink(line, t_sink_user);
    else {
        fputs(line, stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
}

#define CHECK(cond)                                                    \
    do {                                                               \
        t_checks++;                                                    \
        if (!(cond)) {                                                 \
            t_failed++;                                                \
            say("  FAIL %s:%d: %s (errno %d)", __FILE__, __LINE__, #cond, *mg_errno_ptr()); \
        }                                                              \
    } while (0)

#define CHECK_INT(expr, want)                                                                      \
    do {                                                                                           \
        long long got_ = (long long)(expr), want_ = (long long)(want);                             \
        t_checks++;                                                                                \
        if (got_ != want_) {                                                                       \
            t_failed++;                                                                            \
            say("  FAIL %s:%d: %s = %lld, expected %lld", __FILE__, __LINE__, #expr, got_, want_); \
        }                                                                                          \
    } while (0)

/* Linux's numbers, as an app has them. */
enum {
    AF_UNIX_ = 1, AF_INET_ = 2, AF_INET6_ = 10, SOCK_STREAM_ = 1, SOCK_DGRAM_ = 2, SOCK_SEQPACKET_ = 5, SOCK_NONBLOCK_ = 04000, SOCK_CLOEXEC_ = 02000000,
    AF_NETLINK_ = 16, SOCK_RAW_ = 3, RTM_GETLINK_ = 18, RTM_GETADDR_ = 22, RTM_GETROUTE_ = 26,
    SOL_SOCKET_ = 1, SO_REUSEADDR_ = 2, SO_TYPE_ = 3, SO_ERROR_ = 4, SO_SNDBUF_ = 7, SO_RCVBUF_ = 8, SO_KEEPALIVE_ = 9, SO_PRIORITY_ = 12, SO_LINGER_ = 13, SO_REUSEPORT_ = 15,
    SO_RCVTIMEO_ = 20, SO_SNDTIMEO_ = 21, SO_ACCEPTCONN_ = 30, SO_DOMAIN_ = 39, IPPROTO_TCP_ = 6, IPPROTO_UDP_ = 17, IPPROTO_IPV6_ = 41,
    TCP_NODELAY_ = 1, TCP_KEEPIDLE_ = 4,
    IPV6_V6ONLY_ = 26, MSG_PEEK_ = 2, MSG_TRUNC_ = 0x20, MSG_DONTWAIT_ = 0x40, MSG_WAITALL_ = 0x100, SHUT_RD_ = 0, SHUT_WR_ = 1, SHUT_RDWR_ = 2,
    POLLIN_ = 1, POLLOUT_ = 4, POLLERR_ = 8, POLLHUP_ = 0x10, POLLNVAL_ = 0x20, POLLRDHUP_ = 0x2000, O_NONBLOCK_ = 04000, F_GETFL_ = 3, F_SETFL_ = 4,
    F_GETFD_ = 1, FIONREAD_ = 0x541B, SIOCGIFFLAGS_ = 0x8913, SIOCGIFINDEX_ = 0x8933, IFF_UP_ = 1, IFF_LOOPBACK_ = 8, EPOLLIN_ = 1, EPOLLET_ = (int)0x80000000u,
    EPOLL_CTL_ADD_ = 1, AI_PASSIVE_ = 1, AI_CANONNAME_ = 2, AI_NUMERICHOST_ = 4, AI_ADDRCONFIG_ = 0x400, NI_NUMERICHOST_ = 2, NI_NUMERICSERV_ = 8,
    NI_NAMEREQD_ = 4, EAI_BADFLAGS_ = 3, EAI_NONAME_ = 8, EAI_SERVICE_ = 9,
};
#define S_IFMT_ 0170000u
#define S_IFSOCK_ 0140000u

/* Bionic's structures: pointers and size_t the host's own, which on the phone and under qemu are bionic's 32 bits. */
typedef struct t_iovec {
    void *base;
    size_t len;
} t_iovec;
typedef struct t_msghdr {
    void *name;
    u32 namelen;
    t_iovec *iov;
    size_t iovlen;
    void *control;
    size_t controllen;
    int flags;
} t_msghdr;
/* (The kernel's epoll_event is packed on the x86s: its data at 4, at 8 on ARM.) */
#if MG_ARCH_X86_64 || MG_ARCH_X86
#pragma pack(push, 4)
#endif
typedef struct t_epoll_event {
    u32 events;
    u64 data;
} t_epoll_event;
#if MG_ARCH_X86_64 || MG_ARCH_X86
#pragma pack(pop)
#endif
/* A struct timeval: a time_t and a long, 16 bytes in 64-bit Android. A struct stat's st_mode: at 24 on x86_64, at 16 elsewhere. */
typedef glong t_timeval[2];
enum { ST_MODE_AT = MG_ARCH_X86_64 ? 24 : 16, ST_BYTES = 160 };
typedef struct t_addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    u32 ai_addrlen;
    char *ai_canonname;
    u8 *ai_addr;
    struct t_addrinfo *ai_next;
} t_addrinfo;
typedef struct t_hostent {
    char *h_name;
    char **h_aliases;
    int h_addrtype, h_length;
    char **h_addr_list;
} t_hostent;
typedef struct t_ifaddrs {
    struct t_ifaddrs *ifa_next;
    char *ifa_name;
    u32 ifa_flags;
    u8 *ifa_addr, *ifa_netmask, *ifa_ifu;
    void *ifa_data;
} t_ifaddrs;
typedef struct t_sigaction {
    u32 handler, mask, flags, restorer;
} t_sigaction;

static struct {
    int (*socket)(int, int, int);
    int (*socketpair)(int, int, int, int *);
    int (*bind)(int, const void *, u32);
    int (*listen)(int, int);
    int (*accept)(int, void *, u32 *);
    int (*accept4)(int, void *, u32 *, int);
    int (*connect)(int, const void *, u32);
    i32 (*send)(int, const void *, u32, int);
    i32 (*recv)(int, void *, u32, int);
    i32 (*sendto)(int, const void *, u32, int, const void *, u32);
    i32 (*recvfrom)(int, void *, u32, int, void *, u32 *);
    i32 (*sendmsg)(int, const t_msghdr *, int);
    i32 (*recvmsg)(int, t_msghdr *, int);
    int (*shutdown)(int, int);
    int (*getsockname)(int, void *, u32 *);
    int (*getpeername)(int, void *, u32 *);
    int (*setsockopt)(int, int, int, const void *, u32);
    int (*getsockopt)(int, int, int, void *, u32 *);
    int (*close)(int);
    i32 (*read)(int, void *, u32);
    i32 (*write)(int, const void *, u32);
    int (*poll)(mg_pollfd *, unsigned, int);
    int (*select)(int, u32 *, u32 *, u32 *, glong *);
    int (*epoll_create1)(int);
    int (*epoll_ctl)(int, int, int, const t_epoll_event *);
    int (*epoll_wait)(int, t_epoll_event *, int, int);
    int (*pipe2)(int *, int);
    int (*eventfd)(unsigned, int);
    int (*fcntl)(int, int, int);
    int (*ioctl)(int, unsigned, void *);
    int (*fstat)(int, void *);
    int (*dup2)(int, int);
    int (*getaddrinfo)(const char *, const char *, const t_addrinfo *, t_addrinfo **);
    int (*android_getaddrinfofornet)(const char *, const char *, const t_addrinfo *, unsigned, unsigned, t_addrinfo **);
    void (*freeaddrinfo)(t_addrinfo *);
    int (*getnameinfo)(const void *, u32, char *, size_t, char *, size_t, int);
    const char *(*gai_strerror)(int);
    int (*inet_pton)(int, const char *, void *);
    const char *(*inet_ntop)(int, const void *, char *, u32);
    int (*inet_aton)(const char *, u32 *);
    int (*getifaddrs)(t_ifaddrs **);
    void (*freeifaddrs)(t_ifaddrs *);
    u32 (*if_nametoindex)(const char *);
    char *(*if_indextoname)(u32, char *);
    t_hostent *(*gethostbyname)(const char *);
    int (*sigaction)(int, const t_sigaction *, t_sigaction *);
} N;

static bool libc_found(void)
{
    static const char *const names[] = { "socket", "socketpair", "bind", "listen", "accept", "accept4", "connect", "send", "recv", "sendto", "recvfrom",
                                         "sendmsg", "recvmsg", "shutdown", "getsockname", "getpeername", "setsockopt", "getsockopt", "close", "read", "write",
                                         "poll", "select", "epoll_create1", "epoll_ctl", "epoll_wait", "pipe2", "eventfd", "fcntl", "ioctl", "fstat", "dup2",
                                         "getaddrinfo", "android_getaddrinfofornet", "freeaddrinfo", "getnameinfo", "gai_strerror", "inet_pton", "inet_ntop",
                                         "inet_aton", "getifaddrs", "freeifaddrs", "if_nametoindex", "if_indextoname", "gethostbyname", "sigaction" };
    void **slot = (void **)&N;
    size_t i;
    for (i = 0; i < MG_COUNT(names); i++) {
        slot[i] = mg_bionic_find(names[i]);
        if (!slot[i]) return false;
    }
    return true;
}

static int err(void) { return *mg_errno_ptr(); }
static u64 now_ms(void) { return mg_time_monotonic_ns() / 1000000ull; }

static const u8 k_lo4[4] = { 127, 0, 0, 1 };
static const u8 k_any6[16] = { 0 };
static const u8 k_mapped_lo[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 127, 0, 0, 1 };

static u32 sa4(u8 *sa, const u8 *ip, u16 port)
{
    memset(sa, 0, 16);
    mg_wr16(sa, AF_INET_);
    sa[2] = (u8)(port >> 8);
    sa[3] = (u8)port;
    memcpy(sa + 4, ip, 4);
    return 16;
}

static u32 sa6(u8 *sa, const u8 *ip, u16 port)
{
    memset(sa, 0, 28);
    mg_wr16(sa, AF_INET6_);
    sa[2] = (u8)(port >> 8);
    sa[3] = (u8)port;
    memcpy(sa + 8, ip, 16);
    return 28;
}

static u16 port_of(const u8 *sa) { return (u16)((sa[2] << 8) | sa[3]); }

/* A TCP server on 127.0.0.1 (or :: with `v6`, which takes IPv4 too) on a port of the system's choosing: the descriptor, its port in *port. */
static int listener(bool v6, u16 *port)
{
    u8 sa[28];
    u32 len = sizeof(sa);
    int s = N.socket(v6 ? AF_INET6_ : AF_INET_, SOCK_STREAM_, 0);
    if (s < 0) return -1;
    if ((v6 ? N.bind(s, sa, sa6(sa, k_any6, 0)) : N.bind(s, sa, sa4(sa, k_lo4, 0))) != 0 || N.listen(s, 8) != 0 || N.getsockname(s, sa, &len) != 0) {
        N.close(s);
        return -1;
    }
    *port = port_of(sa);
    return s;
}

/* A connected pair over loopback TCP: *a the connecting end, *b the accepted one. */
static bool tcp_pair(int *a, int *b)
{
    u16 port = 0;
    u8 sa[16];
    int l = listener(false, &port);
    *a = *b = -1;
    if (l < 0) return false;
    *a = N.socket(AF_INET_, SOCK_STREAM_, 0);
    if (*a < 0 || N.connect(*a, sa, sa4(sa, k_lo4, port)) != 0) {
        N.close(l);
        return false;
    }
    *b = N.accept(l, NULL, NULL);
    N.close(l);
    return *b >= 0;
}

static u32 fnv(const u8 *p, u32 n, u32 h)
{
    u32 i;
    for (i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* ------------------------------------------------ TCP, blocking, both ways */

typedef struct client_job {
    u16 port;
    bool v6;
    int fd;
    int result, error;
    char got[32];
    u8 own[28];
    u32 own_len;
} client_job;

/* Connects to the port (as libcore does: an IPv6 socket, the IPv4 loopback written ::ffff:127.0.0.1), says "hello", reads the answer, closes. */
static MG_HOSTCB void client_main(void *arg)
{
    client_job *j = (client_job *)arg;
    u8 sa[28];
    i32 n;
    j->fd = N.socket(j->v6 ? AF_INET6_ : AF_INET_, SOCK_STREAM_, 0);
    j->result = j->v6 ? N.connect(j->fd, sa, sa6(sa, k_mapped_lo, j->port)) : N.connect(j->fd, sa, sa4(sa, k_lo4, j->port));
    j->error = err();
    if (j->result != 0) return;
    j->own_len = sizeof(j->own);
    N.getsockname(j->fd, j->own, &j->own_len);
    N.send(j->fd, "hello", 5, 0);
    n = N.recv(j->fd, j->got, 5, MSG_WAITALL_);
    j->got[n > 0 ? n : 0] = 0;
    N.close(j->fd);
}

static void test_tcp_blocking(bool v6)
{
    client_job job;
    u8 peer[28];
    u32 peer_len = sizeof(peer);
    char buf[16];
    mg_thread *t;
    u16 port = 0;
    int l = listener(v6, &port), c;
    i32 n;
    say("network: TCP over %s, blocking, a server and a client in one process", v6 ? "IPv6 (the client reaching it as ::ffff:127.0.0.1)" : "IPv4");
    CHECK(l >= 0 && port > 0);
    if (l < 0) return;
    memset(&job, 0, sizeof(job));
    job.port = port;
    job.v6 = v6;
    t = mg_thread_start(client_main, &job, 256 * 1024, "net-client");
    c = N.accept(l, peer, &peer_len);
    CHECK(c >= 0);
    n = c >= 0 ? N.recv(c, buf, 5, MSG_WAITALL_) : -1;
    CHECK(n == 5 && !memcmp(buf, "hello", 5));
    CHECK(c >= 0 && N.send(c, "world", 5, 0) == 5);
    mg_thread_join(t);
    CHECK_INT(job.result, 0);
    CHECK(!strcmp(job.got, "world"));
    /* What the server says of its peer is what the client says of itself. */
    if (v6) {
        CHECK(peer_len == 28 && mg_rd16(peer) == AF_INET6_ && !memcmp(peer + 8, k_mapped_lo, 16));
        CHECK(job.own_len == 28 && mg_rd16(job.own) == AF_INET6_ && port_of(job.own) == port_of(peer));
    } else {
        CHECK(peer_len == 16 && mg_rd16(peer) == AF_INET_ && !memcmp(peer + 4, k_lo4, 4) && port_of(peer) == port_of(job.own));
    }
    /* After the client is gone: the end, then nothing. */
    CHECK(c >= 0 && N.recv(c, buf, sizeof(buf), 0) == 0);
    if (c >= 0) N.close(c);
    N.close(l);
}

/* ------------------------------------- connecting without blocking, refusal */

static void test_nonblocking_connect(void)
{
    mg_pollfd p;
    u8 sa[16];
    u16 port = 0;
    int l = listener(false, &port), s, r, e, v = -1, c, n;
    u32 len = sizeof(v);
    u64 t0;
    say("network: a connection made without blocking: EINPROGRESS, poll for writability, SO_ERROR");
    s = N.socket(AF_INET_, SOCK_STREAM_ | SOCK_NONBLOCK_, 0);
    CHECK(l >= 0 && s >= 0);
    /* (Never connected yet, poll on Linux says writable and hung up.) */
    p.fd = s;
    p.events = POLLIN_ | POLLOUT_;
    CHECK(N.poll(&p, 1, 0) == 1 && p.revents == (POLLOUT_ | POLLHUP_));
    r = N.connect(s, sa, sa4(sa, k_lo4, port));
    e = err();
    CHECK(r == 0 || e == GE_INPROGRESS);
    p.events = POLLOUT_;
    CHECK(N.poll(&p, 1, 3000) == 1 && (p.revents & POLLOUT_) && !(p.revents & POLLERR_));
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_ERROR_, &v, &len) == 0 && v == 0 && len == 4);
    /* Asked again once it is made: EISCONN, as Linux says. */
    CHECK(N.connect(s, sa, 16) == -1 && err() == GE_ISCONN);
    c = N.accept(l, NULL, NULL);
    CHECK(c >= 0);
    /* Non-blocking reads with nothing there; MSG_DONTWAIT on a blocking one. */
    CHECK(N.recv(s, sa, 1, 0) == -1 && err() == GE_AGAIN);
    CHECK(N.recv(c, sa, 1, MSG_DONTWAIT_) == -1 && err() == GE_AGAIN);
    N.close(c);
    N.close(s);
    N.close(l);

    say("network: refused: a port nobody listens on, not blocking and blocking");
    l = listener(false, &port);
    N.close(l);
    s = N.socket(AF_INET_, SOCK_STREAM_ | SOCK_NONBLOCK_, 0);
    t0 = now_ms();
    r = N.connect(s, sa, sa4(sa, k_lo4, port));
    e = err();
    if (r == -1 && e == GE_INPROGRESS) {
        p.fd = s;
        p.events = POLLOUT_;
        n = N.poll(&p, 1, 5000);
        CHECK(n == 1 && (p.revents & POLLERR_));
        if (n == 1) {
            len = sizeof(v);
            CHECK(N.getsockopt(s, SOL_SOCKET_, SO_ERROR_, &v, &len) == 0 && v == GE_CONNREFUSED);
            /* Asked for, the error is gone. */
            len = sizeof(v);
            CHECK(N.getsockopt(s, SOL_SOCKET_, SO_ERROR_, &v, &len) == 0 && v == 0);
        }
    } else {
        CHECK(r == -1 && e == GE_CONNREFUSED);
    }
    say("  connect and poll took %d ms", (int)(now_ms() - t0));
    N.close(s);
    s = N.socket(AF_INET_, SOCK_STREAM_, 0);
    {
        t_timeval timeout = { 5, 0 };
        CHECK(N.setsockopt(s, SOL_SOCKET_, SO_SNDTIMEO_, timeout, sizeof(timeout)) == 0);
    }
    t0 = now_ms();
    r = N.connect(s, sa, 16);
    CHECK(r == -1 && err() == GE_CONNREFUSED);
    say("  refused after %d ms", (int)(now_ms() - t0));
    N.close(s);
}

/* -------------------------------------------------- accept with a timeout */

typedef struct late_job {
    u16 port;
    int delay_ms;
    int fd;
} late_job;

static MG_HOSTCB void late_connect(void *arg)
{
    late_job *j = (late_job *)arg;
    u8 sa[16];
    mg_sleep_ns((u64)j->delay_ms * 1000000ull);
    j->fd = N.socket(AF_INET_, SOCK_STREAM_, 0);
    N.connect(j->fd, sa, sa4(sa, k_lo4, j->port));
}

static void test_accept_timeout(void)
{
    mg_pollfd p;
    late_job job;
    mg_thread *t;
    u16 port = 0;
    int l = listener(false, &port), r, c;
    u64 t0;
    say("network: accept with a timeout, through poll");
    CHECK(l >= 0);
    p.fd = l;
    p.events = POLLIN_;
    t0 = now_ms();
    r = N.poll(&p, 1, 200);
    t0 = now_ms() - t0;
    CHECK(r == 0 && t0 >= 180 && t0 < 1500);
    say("  nobody came: poll ended after %d ms of 200", (int)t0);
    /* Somebody comes 100 ms into a wait of 5 s: the wait ends then, not at its end. */
    job.port = port;
    job.delay_ms = 100;
    job.fd = -1;
    t = mg_thread_start(late_connect, &job, 128 * 1024, "net-late");
    t0 = now_ms();
    r = N.poll(&p, 1, 5000);
    t0 = now_ms() - t0;
    CHECK(r == 1 && p.revents == POLLIN_ && t0 < 2000);
    say("  a connection 100 ms in: poll ended after %d ms", (int)t0);
    c = N.accept4(l, NULL, NULL, SOCK_NONBLOCK_ | SOCK_CLOEXEC_);
    CHECK(c >= 0 && (N.fcntl(c, F_GETFL_, 0) & O_NONBLOCK_) && N.fcntl(c, F_GETFD_, 0) == 1);
    /* None waiting now: a non-blocking accept says so. */
    CHECK(N.fcntl(l, F_SETFL_, O_NONBLOCK_) == 0 && N.accept(l, NULL, NULL) == -1 && err() == GE_AGAIN);
    mg_thread_join(t);
    N.close(job.fd);
    N.close(c);
    N.close(l);
}

/* ------------------------------------------------------- large transfers */

typedef struct pump_job {
    int fd;
    u32 total, sent, hash;
    bool nonblock;
} pump_job;

/* Sends `total` bytes of a pattern in pieces of changing size; blocking, or with poll for room when the socket is non-blocking. */
static MG_HOSTCB void pump_main(void *arg)
{
    pump_job *j = (pump_job *)arg;
    u8 *buf = (u8 *)mg_alloc(70000);
    u32 piece = 1, i;
    j->hash = 2166136261u;
    while (j->sent < j->total) {
        u32 n = j->total - j->sent < piece ? j->total - j->sent : piece;
        i32 r;
        for (i = 0; i < n; i++) buf[i] = (u8)((j->sent + i) * 7 + ((j->sent + i) >> 13));
        r = N.send(j->fd, buf, n, 0);
        if (r < 0 && j->nonblock && err() == GE_AGAIN) {
            mg_pollfd p;
            p.fd = j->fd;
            p.events = POLLOUT_;
            if (N.poll(&p, 1, 10000) != 1) break;
            continue;
        }
        if (r <= 0) break;
        j->hash = fnv(buf, (u32)r, j->hash);
        j->sent += (u32)r;
        piece = piece * 3 + 1;
        if (piece > 65536) piece = 1 + piece % 9973;
    }
    free(buf);
}

static void test_large(bool nonblocking_writer)
{
    pump_job job;
    mg_thread *t;
    u8 *buf = (u8 *)mg_alloc(7777);
    u32 got = 0, hash = 2166136261u;
    int a, b;
    u64 t0;
    say("network: 6 MB over loopback TCP in pieces of every size, %s, the reader starting late", nonblocking_writer ? "the writer not blocking and waiting with poll" : "blocking");
    CHECK(tcp_pair(&a, &b));
    memset(&job, 0, sizeof(job));
    job.fd = a;
    job.total = 6u << 20;
    job.nonblock = nonblocking_writer;
    if (nonblocking_writer) N.fcntl(a, F_SETFL_, O_NONBLOCK_);
    t0 = now_ms();
    t = mg_thread_start(pump_main, &job, 256 * 1024, "net-pump");
    /* (The writer fills what the system holds and has to wait for room.) */
    mg_sleep_ns(150000000ull);
    for (;;) {
        i32 n = N.recv(b, buf, 7777, 0);
        if (n <= 0) break;
        hash = fnv(buf, (u32)n, hash);
        got += (u32)n;
        if (got >= job.total) break;
    }
    mg_thread_join(t);
    CHECK(job.sent == job.total && got == job.total && hash == job.hash);
    say("  %u bytes in %d ms, the same as were sent", got, (int)(now_ms() - t0));
    N.close(a);
    N.close(b);
    free(buf);
}

/* ------------------------------------------------------- shutdown and EOF */

static void test_shutdown(void)
{
    mg_pollfd p;
    char buf[16];
    int a, b;
    say("network: shutdown and the end of a stream");
    CHECK(tcp_pair(&a, &b));
    CHECK(N.send(a, "last", 4, 0) == 4 && N.shutdown(a, SHUT_WR_) == 0);
    /* The other side reads what was sent, then the end; poll says readable and that the peer is done. */
    CHECK(N.recv(b, buf, sizeof(buf), MSG_WAITALL_) == 4 && !memcmp(buf, "last", 4));
    p.fd = b;
    p.events = POLLIN_ | POLLRDHUP_;
    CHECK(N.poll(&p, 1, 2000) == 1 && (p.revents & POLLIN_) && (p.revents & POLLRDHUP_));
    CHECK(N.recv(b, buf, sizeof(buf), 0) == 0 && N.read(b, buf, sizeof(buf)) == 0);
    /*
     * And so the moment the end is in, again and again: on Windows select calls the socket readable before the wait that
     * takes its FD_CLOSE has run, and poll said POLLIN without POLLRDHUP then (one run in a few of the x64 tests).
     */
    {
        int i, c, d, alone = 0;
        for (i = 0; i < 100; i++) {
            if (!tcp_pair(&c, &d)) {
                alone = -1;
                break;
            }
            N.shutdown(c, SHUT_WR_);
            p.fd = d;
            p.events = POLLIN_ | POLLRDHUP_;
            p.revents = 0;
            if (N.poll(&p, 1, 2000) != 1 || !(p.revents & POLLRDHUP_)) alone++;
            N.close(c);
            N.close(d);
        }
        CHECK_INT(alone, 0);
    }
    /* Writing the other way still works. */
    CHECK(N.send(b, "back", 4, 0) == 4 && N.recv(a, buf, 4, MSG_WAITALL_) == 4 && !memcmp(buf, "back", 4));
    /* What was shut down for writing refuses to write (EPIPE). */
    CHECK(N.send(a, "x", 1, 0) == -1 && err() == GE_PIPE);
    CHECK(N.shutdown(a, 7) == -1 && err() == GE_INVAL);
    N.close(b);
    CHECK(N.recv(a, buf, sizeof(buf), 0) == 0);
    N.close(a);
    /* A socket that was never connected cannot be shut down, nor asked its peer. */
    a = N.socket(AF_INET_, SOCK_STREAM_, 0);
    CHECK(N.shutdown(a, SHUT_RDWR_) == -1 && err() == GE_NOTCONN);
    {
        u8 sa[28];
        u32 len = sizeof(sa);
        CHECK(N.getpeername(a, sa, &len) == -1 && err() == GE_NOTCONN);
    }
    N.close(a);
}

/* -------------------------------------------------------------------- UDP */

static void test_udp(void)
{
    u8 sa_a[16], sa_b[16], from[28], buf[64];
    u32 len, from_len;
    t_iovec iov[2];
    t_msghdr m;
    char part1[3], part2[8];
    int a = N.socket(AF_INET_, SOCK_DGRAM_, 0), b = N.socket(AF_INET_, SOCK_DGRAM_, IPPROTO_UDP_), v = 0;
    say("network: UDP over loopback: sendto, recvfrom, connected, a datagram cut short");
    CHECK(a >= 0 && b >= 0);
    CHECK(N.bind(a, sa_a, sa4(sa_a, k_lo4, 0)) == 0 && N.bind(b, sa_b, sa4(sa_b, k_lo4, 0)) == 0);
    len = sizeof(sa_a);
    CHECK(N.getsockname(a, sa_a, &len) == 0 && len == 16 && port_of(sa_a) > 0);
    len = sizeof(sa_b);
    CHECK(N.getsockname(b, sa_b, &len) == 0 && port_of(sa_b) > 0);
    len = sizeof(v);
    CHECK(N.getsockopt(a, SOL_SOCKET_, SO_TYPE_, &v, &len) == 0 && v == SOCK_DGRAM_);
    CHECK(N.sendto(a, "ping", 4, 0, sa_b, 16) == 4);
    from_len = sizeof(from);
    CHECK(N.recvfrom(b, buf, sizeof(buf), 0, from, &from_len) == 4 && !memcmp(buf, "ping", 4));
    CHECK(from_len == 16 && mg_rd16(from) == AF_INET_ && port_of(from) == port_of(sa_a) && !memcmp(from + 4, k_lo4, 4));
    /* Connected: send and recv without addresses, and the peer known. */
    CHECK(N.connect(b, sa_a, 16) == 0 && N.send(b, "pong", 4, 0) == 4);
    CHECK(N.recv(a, buf, sizeof(buf), 0) == 4 && !memcmp(buf, "pong", 4));
    len = sizeof(from);
    CHECK(N.getpeername(b, from, &len) == 0 && port_of(from) == port_of(sa_a));
    /* Gathered from two pieces, scattered into two, and a datagram longer than the buffer cut short and said so. */
    iov[0].base = (void *)"abc";
    iov[0].len = 3;
    iov[1].base = (void *)"defghij";
    iov[1].len = 7;
    memset(&m, 0, sizeof(m));
    m.iov = iov;
    m.iovlen = 2;
    CHECK(N.sendmsg(b, &m, 0) == 10);
    iov[0].base = part1;
    iov[0].len = 3;
    iov[1].base = part2;
    iov[1].len = 4;
    m.name = from;
    m.namelen = sizeof(from);
    CHECK(N.recvmsg(a, &m, 0) == 7 && !memcmp(part1, "abc", 3) && !memcmp(part2, "defg", 4) && (m.flags & MSG_TRUNC_) && m.namelen == 16 && m.controllen == 0);
    /*
     * The error queue (MSG_ERRQUEUE), as a QUIC library with IP_RECVERR empties it before it reads: empty, EAGAIN at once,
     * and the datagram that is there stays for the read after it.
     */
    CHECK(N.sendto(a, "quic", 4, 0, sa_b, 16) == 4);
    iov[0].base = buf;
    iov[0].len = sizeof(buf);
    memset(&m, 0, sizeof(m));
    m.iov = iov;
    m.iovlen = 1;
    CHECK(N.recvmsg(b, &m, 0x2000 /* MSG_ERRQUEUE */ | MSG_DONTWAIT_) == -1 && err() == GE_AGAIN);
    CHECK(N.recv(b, buf, sizeof(buf), 0) == 4 && !memcmp(buf, "quic", 4));
    /* A datagram socket has no peer to write to until it is given one (EDESTADDRREQ). */
    CHECK(N.send(a, "x", 1, 0) == -1 && err() == GE_DESTADDRREQ);
    N.close(a);
    N.close(b);
    /*
     * Datagram sockets that all ask for SO_REUSEADDR share a port, as mDNS receivers share 5353 (Google Play services' Cast
     * discovery beside the system's own); one that does not ask finds it taken (EADDRINUSE).
     */
    {
        u8 sa_r[16], sa_s[16];
        int r1 = N.socket(AF_INET_, SOCK_DGRAM_, 0), r2 = N.socket(AF_INET_, SOCK_DGRAM_, 0), r3 = N.socket(AF_INET_, SOCK_DGRAM_, 0), one = 1;
        CHECK(r1 >= 0 && r2 >= 0 && r3 >= 0);
        CHECK(N.setsockopt(r1, SOL_SOCKET_, SO_REUSEADDR_, &one, 4) == 0 && N.setsockopt(r2, SOL_SOCKET_, SO_REUSEADDR_, &one, 4) == 0);
        CHECK(N.bind(r1, sa_r, sa4(sa_r, k_lo4, 0)) == 0);
        len = sizeof(sa_r);
        CHECK(N.getsockname(r1, sa_r, &len) == 0 && port_of(sa_r) > 0);
        CHECK(N.bind(r2, sa_r, 16) == 0);
        len = sizeof(sa_s);
        CHECK(N.getsockname(r2, sa_s, &len) == 0 && port_of(sa_s) == port_of(sa_r));
        CHECK(N.bind(r3, sa_r, 16) == -1 && err() == GE_ADDRINUSE);
        N.close(r1);
        N.close(r2);
        N.close(r3);
    }
    /*
     * SO_REUSEPORT alone shares a datagram port too, and reads back as set (.NET asks for it with every SO_REUSEADDR, Dart
     * for reusePort: issue #90). And a socket that asked for no sharing holds its port alone, as on Linux: a later one that
     * asks for SO_REUSEADDR or SO_REUSEPORT finds the port taken -- EADDRINUSE, never EACCES ("Permission denied", which is
     * what Windows' WSAEACCES of a port held for itself became).
     */
    {
        u8 sa_r[16], sa_s[16];
        int r1 = N.socket(AF_INET_, SOCK_DGRAM_, 0), r2 = N.socket(AF_INET_, SOCK_DGRAM_, 0), one = 1, v = 0, a1, a2, a3, e;
        u16 port;
        CHECK(r1 >= 0 && r2 >= 0);
        CHECK(N.setsockopt(r1, SOL_SOCKET_, SO_REUSEPORT_, &one, 4) == 0 && N.setsockopt(r2, SOL_SOCKET_, SO_REUSEPORT_, &one, 4) == 0);
        CHECK(N.bind(r1, sa_r, sa4(sa_r, k_lo4, 0)) == 0);
        len = sizeof(sa_r);
        CHECK(N.getsockname(r1, sa_r, &len) == 0 && port_of(sa_r) > 0);
        port = port_of(sa_r);
        e = N.bind(r2, sa_r, 16);
        say("  two datagram sockets with SO_REUSEPORT on one port: the second's bind %d (errno %d)", e, e ? err() : 0);
        CHECK(e == 0);
        len = sizeof(sa_s);
        CHECK(N.getsockname(r2, sa_s, &len) == 0 && port_of(sa_s) == port);
        len = 4;
        CHECK(N.getsockopt(r2, SOL_SOCKET_, SO_REUSEPORT_, &v, &len) == 0 && v == 1);
        N.close(r1);
        N.close(r2);
        a1 = N.socket(AF_INET_, SOCK_DGRAM_, 0);
        a2 = N.socket(AF_INET_, SOCK_DGRAM_, 0);
        a3 = N.socket(AF_INET_, SOCK_DGRAM_, 0);
        CHECK(a1 >= 0 && a2 >= 0 && a3 >= 0);
        CHECK(N.setsockopt(a2, SOL_SOCKET_, SO_REUSEADDR_, &one, 4) == 0 && N.setsockopt(a3, SOL_SOCKET_, SO_REUSEPORT_, &one, 4) == 0);
        /* (the port the two above had, free again: a port asked for by number, as a server's is) */
        CHECK(N.bind(a1, sa_r, sa4(sa_r, k_lo4, port)) == 0);
        e = N.bind(a2, sa_r, 16) == -1 ? err() : 0;
        say("  a datagram port held alone, bound again with SO_REUSEADDR: errno %d", e);
        CHECK_INT(e, GE_ADDRINUSE);
        CHECK(N.bind(a3, sa_r, 16) == -1 && err() == GE_ADDRINUSE);
        N.close(a1);
        N.close(a2);
        N.close(a3);
    }
    /*
     * A socket with a peer of its own whose port nobody listens on hears of the refusal: its next receive fails with
     * ECONNREFUSED, as Linux's does -- a QUIC client then goes over to TCP at once instead of waiting out its handshake.
     */
    {
        u8 sa_c[16];
        t_timeval tv = { 2, 0 };
        int c = N.socket(AF_INET_, SOCK_DGRAM_, 0), d = N.socket(AF_INET_, SOCK_DGRAM_, 0), r, e;
        CHECK(c >= 0 && d >= 0 && N.bind(d, sa_c, sa4(sa_c, k_lo4, 0)) == 0);
        len = sizeof(sa_c);
        CHECK(N.getsockname(d, sa_c, &len) == 0 && port_of(sa_c) > 0);
        N.close(d);
        CHECK(N.connect(c, sa_c, 16) == 0 && N.send(c, "x", 1, 0) == 1);
        CHECK(N.setsockopt(c, SOL_SOCKET_, SO_RCVTIMEO_, tv, sizeof(tv)) == 0);
        r = N.recv(c, buf, sizeof(buf), 0);
        e = err();
        say("  a peer of its own that nobody listens for: the receive %d, errno %d", r, r < 0 ? e : 0);
        CHECK(r == -1 && e == GE_CONNREFUSED);
        N.close(c);
    }
}

/*
 * A ping socket (Linux's SOCK_DGRAM with IPPROTO_ICMP), as Android's InetAddress.isReachable opens one: an echo request to
 * 127.0.0.1 and its reply, the identifier the socket's port as getsockname says it and the sequence and data the
 * request's; and a request that is no echo refused. Where the host gives a program without privileges no such socket
 * (Linux's net.ipv4.ping_group_range), that is said and the rest left out; on Windows the core makes it (IcmpSendEcho2)
 * and it must work.
 */
static void test_ping(void)
{
    u8 req[14] = { 8, 0, 0, 0, 0, 0, 0, 7, 'm', 'e', 'g', 'l', 'e', 'r' }, reply[64], sa[16], from[28];
    t_timeval tv = { 2, 0 };
    u32 len, from_len;
    int s = N.socket(AF_INET_, SOCK_DGRAM_, 1 /* IPPROTO_ICMP */), n;
    u16 id;
    say("network: a ping socket: an echo request to 127.0.0.1 and its reply");
#if !MG_HOST_WINDOWS
    if (s < 0) {
        say("  (no ping socket for this user here: errno %d)", err());
        return;
    }
#else
    /* (A desktop app container, the package's Self-test: Windows gives it no ICMP echo whatever its capabilities, ping_open.) */
    if (s < 0 && err() == GE_ACCES) {
        say("  (no ping socket in an app container: Windows refuses it ICMP echo, EACCES as Linux says it)");
        return;
    }
#endif
    CHECK(s >= 0);
    if (s < 0) return;
    CHECK(N.setsockopt(s, SOL_SOCKET_, SO_RCVTIMEO_, tv, sizeof(tv)) == 0);
    CHECK_INT(N.sendto(s, req, sizeof(req), 0, sa, sa4(sa, k_lo4, 0)), sizeof(req));
    len = sizeof(sa);
    CHECK(N.getsockname(s, sa, &len) == 0);
    id = port_of(sa);
    from_len = sizeof(from);
    n = N.recvfrom(s, reply, sizeof(reply), 0, from, &from_len);
    CHECK_INT(n, sizeof(req));
    CHECK(reply[0] == 0 && reply[1] == 0 && ((reply[4] << 8) | reply[5]) == id && reply[6] == 0 && reply[7] == 7 && !memcmp(reply + 8, "megler", 6));
    CHECK(from_len == 16 && !memcmp(from + 4, k_lo4, 4));
    req[0] = 13;
    CHECK(N.sendto(s, req, sizeof(req), 0, sa, sa4(sa, k_lo4, 0)) == -1 && err() == GE_INVAL);
    N.close(s);
}

/* ----------------------------------------------------------------- options */

static void test_options(void)
{
    t_timeval tv;
    i32 lg[2];
    u32 len;
    char buf[4];
    int a, b, v, s = N.socket(AF_INET6_, SOCK_STREAM_, 0);
    u64 t0;
    say("network: socket options");
    CHECK(s >= 0);
    v = 1;
    CHECK(N.setsockopt(s, SOL_SOCKET_, SO_REUSEADDR_, &v, 4) == 0);
    v = 0;
    len = 4;
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_REUSEADDR_, &v, &len) == 0 && v == 1);
    v = 1;
    CHECK(N.setsockopt(s, SOL_SOCKET_, SO_KEEPALIVE_, &v, 4) == 0);
    v = 0;
    len = 4;
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_KEEPALIVE_, &v, &len) == 0 && v == 1);
    v = 1;
    CHECK(N.setsockopt(s, IPPROTO_TCP_, TCP_NODELAY_, &v, 4) == 0);
    v = 0;
    len = 4;
    CHECK(N.getsockopt(s, IPPROTO_TCP_, TCP_NODELAY_, &v, &len) == 0 && v == 1);
    v = 60;
    CHECK(N.setsockopt(s, IPPROTO_TCP_, TCP_KEEPIDLE_, &v, 4) == 0);
    v = 0;
    len = 4;
    CHECK(N.getsockopt(s, IPPROTO_TCP_, TCP_KEEPIDLE_, &v, &len) == 0 && v == 60);
    len = 4;
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_RCVBUF_, &v, &len) == 0 && v > 0);
    len = 4;
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_SNDBUF_, &v, &len) == 0 && v > 0);
    len = 4;
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_TYPE_, &v, &len) == 0 && v == SOCK_STREAM_ && len == 4);
    len = 4;
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_DOMAIN_, &v, &len) == 0 && v == AF_INET6_);
    len = 4;
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_ACCEPTCONN_, &v, &len) == 0 && v == 0);
    /* Linux's default for an IPv6 socket, which Android's code counts on: it takes IPv4 too. */
    len = 4;
    CHECK(N.getsockopt(s, IPPROTO_IPV6_, IPV6_V6ONLY_, &v, &len) == 0 && v == 0);
    lg[0] = 1;
    lg[1] = 5;
    CHECK(N.setsockopt(s, SOL_SOCKET_, SO_LINGER_, lg, 8) == 0);
    memset(lg, 0, sizeof(lg));
    len = 8;
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_LINGER_, lg, &len) == 0 && len == 8 && lg[0] == 1 && lg[1] == 5);
    /* One with no meaning here is said to be set; one Linux does not know is refused; a value too short too. */
    v = 6;
    CHECK(N.setsockopt(s, SOL_SOCKET_, SO_PRIORITY_, &v, 4) == 0);
    CHECK(N.setsockopt(s, SOL_SOCKET_, 9999, &v, 4) == -1 && err() == GE_NOPROTOOPT);
    CHECK(N.setsockopt(s, SOL_SOCKET_, SO_KEEPALIVE_, &v, 2) == -1 && err() == GE_INVAL);
    CHECK(N.setsockopt(s, SOL_SOCKET_, SO_TYPE_, &v, 4) == -1 && err() == GE_NOPROTOOPT);
    N.close(s);
    /* On something that is not a socket: ENOTSOCK (libcore asks this of every file it closes). */
    {
        int fds[2];
        len = 4;
        CHECK(N.pipe2(fds, 0) == 0 && N.getsockopt(fds[0], SOL_SOCKET_, SO_TYPE_, &v, &len) == -1 && err() == GE_NOTSOCK);
        N.close(fds[0]);
        N.close(fds[1]);
        CHECK(N.getsockopt(fds[0], SOL_SOCKET_, SO_TYPE_, &v, &len) == -1 && err() == GE_BADF);
    }
    /* SO_RCVTIMEO: a read with nothing coming ends after it with EAGAIN. */
    CHECK(tcp_pair(&a, &b));
    tv[0] = 0;
    tv[1] = 150000;
    CHECK(N.setsockopt(a, SOL_SOCKET_, SO_RCVTIMEO_, tv, sizeof(tv)) == 0);
    memset(tv, 0, sizeof(tv));
    len = sizeof(tv);
    CHECK(N.getsockopt(a, SOL_SOCKET_, SO_RCVTIMEO_, tv, &len) == 0 && tv[0] == 0 && tv[1] == 150000);
    t0 = now_ms();
    CHECK(N.recv(a, buf, 1, 0) == -1 && err() == GE_AGAIN);
    t0 = now_ms() - t0;
    CHECK(t0 >= 130 && t0 < 1500);
    say("  SO_RCVTIMEO of 150 ms: the read gave up after %d ms", (int)t0);
    N.close(a);
    N.close(b);
}

/* --------------------------------------- the descriptor: fstat, fcntl, ioctl */

static void test_descriptor(void)
{
    u8 st[ST_BYTES];
    char buf[8];
    int a, b, n = 0, d;
    say("network: a socket is a descriptor: fstat, fcntl, ioctl, dup, read and write");
    CHECK(tcp_pair(&a, &b));
    memset(st, 0, sizeof(st));
    CHECK(N.fstat(a, st) == 0 && (mg_rd32(st + ST_MODE_AT) & S_IFMT_) == S_IFSOCK_);
    CHECK(N.write(a, "abc", 3) == 3);
    /* FIONREAD says what is there once it is. */
    {
        int tries;
        for (tries = 0; tries < 200 && (N.ioctl(b, FIONREAD_, &n) != 0 || n < 3); tries++) mg_sleep_ns(5000000ull);
    }
    CHECK(n == 3);
    CHECK(N.recv(b, buf, 1, MSG_PEEK_) == 1 && buf[0] == 'a' && N.read(b, buf, 3) == 3 && !memcmp(buf, "abc", 3));
    /* A copy of the descriptor is the same socket; closing one leaves the other. */
    d = N.dup2(b, 77);
    CHECK(d == 77 && N.close(b) == 0 && N.write(a, "xy", 2) == 2 && N.read(d, buf, 2) == 2 && !memcmp(buf, "xy", 2));
    CHECK(N.fcntl(d, F_SETFL_, O_NONBLOCK_) == 0 && (N.fcntl(d, F_GETFL_, 0) & O_NONBLOCK_) && N.read(d, buf, 1) == -1 && err() == GE_AGAIN);
    N.close(d);
    N.close(a);
}

/* ------------------------------------------- waiting over sockets with the rest */

typedef struct poke_job {
    int fd;                            /* written to after the delay: 8 bytes for an eventfd, else one */
    int delay_ms;
    bool eventfd;
} poke_job;

static MG_HOSTCB void poke_main(void *arg)
{
    poke_job *j = (poke_job *)arg;
    u64 one = 1;
    mg_sleep_ns((u64)j->delay_ms * 1000000ull);
    N.write(j->fd, j->eventfd ? (const void *)&one : (const void *)"!", j->eventfd ? 8 : 1);
}

/* Which of the three a poke reaches: the poll that waits on all of them ends at once, saying that one only. */
static void poke_and_poll(mg_pollfd *p, int which, int to_fd, bool is_eventfd, const char *what)
{
    poke_job job;
    mg_thread *t;
    u64 t0;
    int r, i;
    job.fd = to_fd;
    job.delay_ms = 80;
    job.eventfd = is_eventfd;
    t = mg_thread_start(poke_main, &job, 128 * 1024, "net-poke");
    t0 = now_ms();
    r = N.poll(p, 3, 5000);
    t0 = now_ms() - t0;
    mg_thread_join(t);
    CHECK(r == 1 && (p[which].revents & POLLIN_) && t0 < 2500);
    for (i = 0; i < 3; i++)
        if (i != which) CHECK(p[i].revents == 0);
    say("  %s written 80 ms into a wait of 5 s: poll ended after %d ms, that one readable", what, (int)t0);
}

static void test_waiting(void)
{
    mg_pollfd p[3];
    t_epoll_event ev, out[4];
    u32 rd[32], wr[32];
    t_timeval tv;
    char buf[8];
    u64 drained, t0;
    int a, b, fds[2], efd, ep, r, top;
    say("network: poll, select and epoll over a socket, a pipe and an eventfd together");
    CHECK(tcp_pair(&a, &b));
    CHECK(N.pipe2(fds, 0) == 0);
    efd = N.eventfd(0, 0);
    CHECK(efd >= 0);
    p[0].fd = b;
    p[1].fd = fds[0];
    p[2].fd = efd;
    p[0].events = p[1].events = p[2].events = POLLIN_;
    t0 = now_ms();
    r = N.poll(p, 3, 100);
    t0 = now_ms() - t0;
    CHECK(r == 0 && t0 >= 90 && t0 < 1500);
    say("  nothing to read: poll of 100 ms ended after %d ms", (int)t0);
    poke_and_poll(p, 0, a, false, "the socket");
    CHECK(N.read(b, buf, 1) == 1);
    poke_and_poll(p, 1, fds[1], false, "the pipe");
    CHECK(N.read(fds[0], buf, 1) == 1);
    poke_and_poll(p, 2, efd, true, "the eventfd");
    CHECK(N.read(efd, &drained, 8) == 8 && drained == 1);

    /* select: the same three, the socket readable; the timeout says what was left. */
    CHECK(N.send(a, "s", 1, 0) == 1);
    top = b > fds[0] ? b : fds[0];
    top = top > efd ? top : efd;
    memset(rd, 0, sizeof(rd));
    rd[b / 32] |= 1u << (b % 32);
    rd[fds[0] / 32] |= 1u << (fds[0] % 32);
    rd[efd / 32] |= 1u << (efd % 32);
    memset(wr, 0, sizeof(wr));
    wr[fds[1] / 32] |= 1u << (fds[1] % 32);
    tv[0] = 2;
    tv[1] = 0;
    r = N.select(top + 1, rd, wr, NULL, tv);
    CHECK(r == 2 && ((rd[b / 32] >> (b % 32)) & 1) && !((rd[fds[0] / 32] >> (fds[0] % 32)) & 1) && !((rd[efd / 32] >> (efd % 32)) & 1));
    CHECK((wr[fds[1] / 32] >> (fds[1] % 32)) & 1);
    CHECK(tv[0] >= 1 && tv[0] <= 2);
    CHECK(N.read(b, buf, 1) == 1);
    /* Nothing: select times out after its time. */
    memset(rd, 0, sizeof(rd));
    rd[b / 32] |= 1u << (b % 32);
    tv[0] = 0;
    tv[1] = 60000;
    t0 = now_ms();
    r = N.select(b + 1, rd, NULL, NULL, tv);
    t0 = now_ms() - t0;
    CHECK(r == 0 && rd[b / 32] == 0 && t0 >= 50 && t0 < 1500 && tv[0] == 0 && tv[1] == 0);
    /* A descriptor that is not open in a set: EBADF before any wait. */
    memset(rd, 0, sizeof(rd));
    rd[900 / 32] |= 1u << (900 % 32);
    CHECK(N.select(901, rd, NULL, NULL, NULL) == -1 && err() == GE_BADF);

    /* Sparse and dense masks, including bit 31, more than one word and
       more descriptors than fit in the local poll list. */
    {
        int io[40], i, used = 0;
        memset(rd, 0, sizeof(rd));
        for (i = 0; i < 40; i++) {
            int fd = N.eventfd(1, 0);
            CHECK(fd >= 0 && fd < 900);
            if (fd < 0 || fd >= 900) break;
            io[used++] = fd;
            rd[fd / 32] |= 1u << (fd % 32);
        }
        tv[0] = tv[1] = 0;
        rd[900 / 32] |= 1u << (900 % 32);
        CHECK(N.select(900, rd, NULL, NULL, tv) == used);
        CHECK(!(rd[900 / 32] & (1u << (900 % 32))));
        for (i = 0; i < used; i++) CHECK(rd[io[i] / 32] & (1u << (io[i] % 32)));
        rd[900 / 32] |= 1u << (900 % 32);
        CHECK(N.select(901, rd, NULL, NULL, tv) == -1 && err() == GE_BADF);
        for (i = 0; i < used; i++) N.close(io[i]);
    }

    /* epoll: the socket edge-triggered, the pipe and the eventfd level-triggered. */
    ep = N.epoll_create1(0);
    CHECK(ep >= 0);
    ev.events = EPOLLIN_ | (u32)EPOLLET_;
    ev.data = 0x1111222233334444ull;
    CHECK(N.epoll_ctl(ep, EPOLL_CTL_ADD_, b, &ev) == 0);
    ev.events = EPOLLIN_;
    ev.data = 2;
    CHECK(N.epoll_ctl(ep, EPOLL_CTL_ADD_, fds[0], &ev) == 0);
    ev.data = 3;
    CHECK(N.epoll_ctl(ep, EPOLL_CTL_ADD_, efd, &ev) == 0);
    CHECK(N.epoll_ctl(ep, EPOLL_CTL_ADD_, efd, &ev) == -1 && err() == GE_EXIST);
    t0 = now_ms();
    CHECK(N.epoll_wait(ep, out, 4, 80) == 0);
    t0 = now_ms() - t0;
    CHECK(t0 >= 70 && t0 < 1500);
    CHECK(N.send(a, "ep", 2, 0) == 2);
    r = N.epoll_wait(ep, out, 4, 3000);
    CHECK(r == 1 && out[0].events == EPOLLIN_ && out[0].data == 0x1111222233334444ull);
    /* Edge-triggered: not again while nothing new has come, though it is still readable. */
    CHECK(N.epoll_wait(ep, out, 4, 50) == 0);
    CHECK(N.read(b, buf, 2) == 2);
    {
        u64 one = 1;
        CHECK(N.write(efd, &one, 8) == 8);
    }
    r = N.epoll_wait(ep, out, 4, 3000);
    CHECK(r == 1 && out[0].data == 3);
    /* Level-triggered: again, while it is not read. */
    r = N.epoll_wait(ep, out, 4, 0);
    CHECK(r == 1 && out[0].data == 3);
    CHECK(N.read(efd, &drained, 8) == 8);
    N.close(ep);
    N.close(efd);
    N.close(fds[0]);
    N.close(fds[1]);
    N.close(a);
    N.close(b);
}

/* ----------------------------------------------------- the app's own: AF_UNIX */

static void test_unix(void)
{
    mg_pollfd p;
    u8 st[ST_BYTES], sa[112];
    char buf[16];
    t_msghdr m;
    t_iovec iov;
    u32 len;
    int sv[2], v = 0, l, c, s, x;
    say("network: socketpair and named AF_UNIX sockets, the app's own");
    CHECK(N.socketpair(AF_UNIX_, SOCK_STREAM_, 0, sv) == 0);
    CHECK(N.write(sv[0], "ping", 4) == 4 && N.read(sv[1], buf, sizeof(buf)) == 4 && !memcmp(buf, "ping", 4));
    CHECK(N.send(sv[1], "pong", 4, 0) == 4 && N.recv(sv[0], buf, sizeof(buf), 0) == 4 && !memcmp(buf, "pong", 4));
    memset(st, 0, sizeof(st));
    CHECK(N.fstat(sv[0], st) == 0 && (mg_rd32(st + ST_MODE_AT) & S_IFMT_) == S_IFSOCK_);
    len = 4;
    CHECK(N.getsockopt(sv[0], SOL_SOCKET_, SO_TYPE_, &v, &len) == 0 && v == SOCK_STREAM_);
    /* Nothing to read: poll waits; written, it ends. */
    p.fd = sv[1];
    p.events = POLLIN_;
    CHECK(N.poll(&p, 1, 30) == 0);
    {
        poke_job job;
        mg_thread *t;
        job.fd = sv[0];
        job.delay_ms = 50;
        job.eventfd = false;
        t = mg_thread_start(poke_main, &job, 128 * 1024, "net-poke");
        CHECK(N.poll(&p, 1, 5000) == 1 && p.revents == POLLIN_);
        mg_thread_join(t);
        CHECK(N.read(sv[1], buf, 1) == 1);
    }
    CHECK(N.fcntl(sv[1], F_SETFL_, O_NONBLOCK_) == 0 && N.read(sv[1], buf, 1) == -1 && err() == GE_AGAIN);
    /* One end shut down for writing: the other reads the end; closed: writing to it is EPIPE. */
    CHECK(N.shutdown(sv[0], SHUT_WR_) == 0 && N.read(sv[1], buf, 1) == 0);
    CHECK(N.close(sv[0]) == 0 && N.write(sv[1], "x", 1) == -1 && err() == GE_PIPE);
    N.close(sv[1]);

    /* Messages keep their bounds, and one too long for the buffer is cut short and said to be. */
    CHECK(N.socketpair(AF_UNIX_, SOCK_SEQPACKET_ | SOCK_CLOEXEC_, 0, sv) == 0);
    CHECK(N.send(sv[0], "ab", 2, 0) == 2 && N.send(sv[0], "cdefgh", 6, 0) == 6);
    CHECK(N.recv(sv[1], buf, sizeof(buf), 0) == 2 && !memcmp(buf, "ab", 2));
    memset(&m, 0, sizeof(m));
    iov.base = buf;
    iov.len = 3;
    m.iov = &iov;
    m.iovlen = 1;
    CHECK(N.recvmsg(sv[1], &m, 0) == 3 && !memcmp(buf, "cde", 3) && (m.flags & MSG_TRUNC_));
    N.close(sv[0]);
    CHECK(N.recv(sv[1], buf, sizeof(buf), 0) == 0);
    N.close(sv[1]);

    /*
     * What libcore does to close a socket another thread is blocked on: a
     * pair, one end shut down both ways and the other closed, put in the
     * socket's place with dup2. The blocked thread then finds the end of a
     * stream, and an accept on it is refused.
     */
    CHECK(N.socketpair(AF_UNIX_, SOCK_STREAM_, 0, sv) == 0);
    CHECK(N.shutdown(sv[0], SHUT_RDWR_) == 0 && N.close(sv[1]) == 0);
    x = N.socket(AF_INET_, SOCK_STREAM_, 0);
    CHECK(N.dup2(sv[0], x) == x && N.close(sv[0]) == 0);
    p.fd = x;
    p.events = POLLIN_;
    CHECK(N.poll(&p, 1, 0) == 1 && (p.revents & POLLIN_) && (p.revents & POLLHUP_));
    CHECK(N.read(x, buf, 1) == 0 && N.accept(x, NULL, NULL) == -1 && err() == GE_INVAL);
    N.close(x);

    /* An automatic binding has a leading NUL and all five hex digits.
       A truncated low digit aliases successive names. */
    memset(sa, 0, sizeof(sa));
    mg_wr16(sa, AF_UNIX_);
    l = N.socket(AF_UNIX_, SOCK_STREAM_, 0);
    CHECK(N.bind(l, sa, 2) == 0);
    len = sizeof(sa);
    CHECK(N.getsockname(l, sa, &len) == 0 && len == 8 && sa[2] == 0);
    CHECK(strspn((const char *)sa + 3, "0123456789abcdef") == 5);
    N.close(l);

    /* A name in the abstract space, listened on and connected to. */
    memset(sa, 0, sizeof(sa));
    mg_wr16(sa, AF_UNIX_);
    memcpy(sa + 3, "megler-net-test", 13);
    l = N.socket(AF_UNIX_, SOCK_STREAM_, 0);
    CHECK(N.bind(l, sa, 2 + 1 + 13) == 0 && N.listen(l, 4) == 0);
    s = N.socket(AF_UNIX_, SOCK_STREAM_, 0);
    CHECK(N.bind(s, sa, 2 + 1 + 13) == -1 && err() == GE_ADDRINUSE);
    CHECK(N.connect(s, sa, 2 + 1 + 13) == 0);
    c = N.accept(l, NULL, NULL);
    CHECK(c >= 0 && N.write(s, "hi", 2) == 2 && N.read(c, buf, 2) == 2 && !memcmp(buf, "hi", 2));
    len = sizeof(sa);
    CHECK(N.getpeername(s, sa, &len) == 0 && len == 2 + 1 + 13 && !memcmp(sa + 3, "megler-net-test", 13));
    N.close(c);
    N.close(s);
    N.close(l);
    s = N.socket(AF_UNIX_, SOCK_STREAM_, 0);
    CHECK(N.connect(s, sa, 2 + 1 + 13) == -1 && err() == GE_CONNREFUSED);
    N.close(s);
}

/*
 * Descriptors passed over a pair (SCM_RIGHTS), as Mojo's channels pass shared memory and other channels between Chrome's
 * processes: each arrives with the first byte of the bytes it was sent with, as a descriptor of the reader's own of the
 * same open file; what the control buffer has no room for, or a plain read, closes and says MSG_CTRUNC; a socket closed
 * with descriptors unread closes them.
 */
typedef struct t_cmsghdr {
    size_t len;
    int level, type;
} t_cmsghdr;
#define T_CMSG_HDR ((sizeof(t_cmsghdr) + sizeof(glong) - 1) & ~(sizeof(glong) - 1))

static i32 send_fds(int s, const char *bytes, u32 n, const int *fds, int nfds)
{
    u8 ctl[64];
    t_iovec iov;
    t_msghdr m;
    t_cmsghdr *c = (t_cmsghdr *)(void *)ctl;
    memset(ctl, 0, sizeof(ctl));
    memset(&m, 0, sizeof(m));
    iov.base = (void *)bytes;
    iov.len = n;
    m.iov = &iov;
    m.iovlen = 1;
    if (nfds) {
        c->len = T_CMSG_HDR + (size_t)nfds * sizeof(int);
        c->level = SOL_SOCKET_;
        c->type = 1; /* SCM_RIGHTS */
        memcpy(ctl + T_CMSG_HDR, fds, (size_t)nfds * sizeof(int));
        m.control = ctl;
        m.controllen = (c->len + sizeof(glong) - 1) & ~(sizeof(glong) - 1);
    }
    return N.sendmsg(s, &m, 0);
}

/* recvmsg into buf; the descriptors received in fds (at most `room` of them, the control buffer's room); *flags the message's. */
static i32 recv_fds(int s, char *buf, u32 n, int *fds, int room, int *nfds, int *flags)
{
    u8 ctl[64];
    t_iovec iov;
    t_msghdr m;
    const t_cmsghdr *c = (const t_cmsghdr *)(const void *)ctl;
    i32 r;
    memset(ctl, 0xEE, sizeof(ctl));
    memset(&m, 0, sizeof(m));
    iov.base = buf;
    iov.len = n;
    m.iov = &iov;
    m.iovlen = 1;
    m.control = room ? ctl : NULL;
    m.controllen = room ? T_CMSG_HDR + (size_t)room * sizeof(int) : 0;
    r = N.recvmsg(s, &m, 0);
    *nfds = 0;
    *flags = m.flags;
    if (r >= 0 && m.controllen >= T_CMSG_HDR && c->level == SOL_SOCKET_ && c->type == 1) {
        *nfds = (int)((c->len - T_CMSG_HDR) / sizeof(int));
        memcpy(fds, ctl + T_CMSG_HDR, (size_t)*nfds * sizeof(int));
    }
    return r;
}

static void test_unix_rights(void)
{
    char buf[16];
    int sv[2], p[2], q[2], got[4], n = 0, flags = 0, two[2];
    say("network: descriptors passed over the app's own sockets (SCM_RIGHTS)");
    CHECK(N.socketpair(AF_UNIX_, SOCK_STREAM_, 0, sv) == 0 && N.pipe2(p, 0) == 0);
    /* A pipe's writing end, sent and closed here: the one received writes into the same pipe. */
    CHECK(N.send(sv[0], "ab", 2, 0) == 2);
    CHECK(send_fds(sv[0], "cd", 2, &p[1], 1) == 2);
    CHECK(N.close(p[1]) == 0);
    CHECK(N.send(sv[0], "ef", 2, 0) == 2);
    /* The bytes before them come alone; then the descriptor with the first byte it was sent with. */
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &flags) == 2 && !memcmp(buf, "ab", 2) && n == 0 && !(flags & 0x8));
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &flags) == 4 && !memcmp(buf, "cdef", 4) && n == 1 && !(flags & 0x8));
    CHECK(n == 1 && got[0] != sv[0] && got[0] != sv[1] && got[0] != p[0]);
    if (n == 1) {
        CHECK(N.write(got[0], "via", 3) == 3 && N.read(p[0], buf, sizeof(buf)) == 3 && !memcmp(buf, "via", 3));
        CHECK(N.close(got[0]) == 0);
    }
    /* Every writing end closed now: the pipe reads its end. */
    CHECK(N.read(p[0], buf, sizeof(buf)) == 0);
    N.close(p[0]);

    /* Two sent, room for one: one given, the other closed, MSG_CTRUNC said. */
    CHECK(N.pipe2(p, 0) == 0 && N.pipe2(q, 0) == 0);
    two[0] = p[1];
    two[1] = q[1];
    CHECK(send_fds(sv[0], "g", 1, two, 2) == 1);
    CHECK(N.close(p[1]) == 0 && N.close(q[1]) == 0);
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 1, &n, &flags) == 1 && buf[0] == 'g' && n == 1 && (flags & 0x8));
    if (n == 1) {
        CHECK(N.write(got[0], "1", 1) == 1 && N.read(p[0], buf, 1) == 1 && buf[0] == '1');
        N.close(got[0]);
    }
    CHECK(N.read(q[0], buf, 1) == 0);
    N.close(p[0]);
    N.close(q[0]);

    /* A plain read takes the bytes and closes what came with them. */
    CHECK(N.pipe2(p, 0) == 0);
    CHECK(send_fds(sv[0], "h", 1, &p[1], 1) == 1 && N.close(p[1]) == 0);
    CHECK(N.read(sv[1], buf, sizeof(buf)) == 1 && buf[0] == 'h');
    CHECK(N.read(p[0], buf, 1) == 0);
    N.close(p[0]);

    /* One that is not open is refused, and nothing is sent. */
    two[0] = 999;
    CHECK(send_fds(sv[0], "i", 1, two, 1) == -1 && err() == GE_BADF);

    /* A socket closed with descriptors unread closes them. */
    CHECK(N.pipe2(p, 0) == 0);
    CHECK(send_fds(sv[0], "j", 1, &p[1], 1) == 1 && N.close(p[1]) == 0);
    CHECK(N.close(sv[1]) == 0);
    CHECK(N.read(p[0], buf, 1) == 0);
    N.close(p[0]);
    N.close(sv[0]);

    /* A message socket: the descriptor is its message's. */
    CHECK(N.socketpair(AF_UNIX_, SOCK_SEQPACKET_, 0, sv) == 0 && N.pipe2(p, 0) == 0);
    CHECK(N.send(sv[0], "k", 1, 0) == 1 && send_fds(sv[0], "lm", 2, &p[1], 1) == 2 && N.close(p[1]) == 0);
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &flags) == 1 && buf[0] == 'k' && n == 0);
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &flags) == 2 && !memcmp(buf, "lm", 2) && n == 1);
    if (n == 1) {
        CHECK(N.write(got[0], "z", 1) == 1 && N.read(p[0], buf, 1) == 1 && buf[0] == 'z');
        N.close(got[0]);
    }
    N.close(p[0]);
    N.close(sv[0]);
    N.close(sv[1]);
}

/* --------------------------------------------------------------- names */

static void test_names(void)
{
    t_addrinfo hints, *res = NULL, *ai;
    t_hostent *h;
    char host[64], serv[16], text[64];
    u8 sa[16], a6[16], a4[4];
    u32 v4 = 0;
    int r, n;
    say("network: getaddrinfo, getnameinfo and the text of addresses");
    /* "localhost", as libcore's InetAddress asks for it: no network needed, one address, every field as bionic fills it. */
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = 0;
    hints.ai_socktype = SOCK_STREAM_;
    hints.ai_flags = AI_ADDRCONFIG_;
    r = N.android_getaddrinfofornet("localhost", NULL, &hints, 0, 0, &res);
    CHECK_INT(r, 0);
    if (!r && res) {
        ai = res;
        CHECK_INT(ai->ai_flags, AI_ADDRCONFIG_);
        CHECK_INT(ai->ai_family, AF_INET_);
        CHECK_INT(ai->ai_socktype, SOCK_STREAM_);
        CHECK_INT(ai->ai_protocol, IPPROTO_TCP_);
        CHECK_INT(ai->ai_addrlen, 16);
        CHECK(ai->ai_canonname == NULL);
        CHECK(ai->ai_addr && mg_rd16(ai->ai_addr) == AF_INET_ && port_of(ai->ai_addr) == 0 && !memcmp(ai->ai_addr + 4, k_lo4, 4));
        CHECK(ai->ai_next == NULL);
        if (sizeof(void *) == 4) {
            /* As the guest's code reads it: bionic's (BSD's) order, the canonical name at 20 and the address at 24. */
            const u32 *w = (const u32 *)(const void *)ai;
            CHECK(w[0] == (u32)AI_ADDRCONFIG_ && w[1] == AF_INET_ && w[2] == SOCK_STREAM_ && w[3] == IPPROTO_TCP_ && w[4] == 16);
            CHECK(w[5] == 0 && w[6] == (u32)(mg_addr)ai->ai_addr && w[7] == 0 && sizeof(t_addrinfo) == 32);
        }
        N.freeaddrinfo(res);
    }
    /* With its canonical name asked for. */
    hints.ai_flags = AI_CANONNAME_;
    res = NULL;
    CHECK(N.getaddrinfo("localhost", "http", &hints, &res) == 0 && res && res->ai_canonname && !strcmp(res->ai_canonname, "localhost") && port_of(res->ai_addr) == 80);
    if (res) N.freeaddrinfo(res);
    /* A number, no type asked for: once as a datagram one and once as a stream one, in that order, with the port. */
    res = NULL;
    r = N.getaddrinfo("192.168.7.9", "8080", NULL, &res);
    CHECK_INT(r, 0);
    for (ai = res, n = 0; ai; ai = ai->ai_next, n++) {
        CHECK(ai->ai_family == AF_INET_ && ai->ai_addrlen == 16 && port_of(ai->ai_addr) == 8080 && ai->ai_addr[4] == 192 && ai->ai_addr[7] == 9);
        CHECK(n == 0 ? ai->ai_socktype == SOCK_DGRAM_ && ai->ai_protocol == IPPROTO_UDP_ : ai->ai_socktype == SOCK_STREAM_ && ai->ai_protocol == IPPROTO_TCP_);
    }
    CHECK_INT(n, 2);
    if (res) N.freeaddrinfo(res);
    /* IPv6 numbers: a scope, and IPv4 written in IPv6. */
    res = NULL;
    hints.ai_flags = 0;
    hints.ai_family = AF_INET6_;
    CHECK(N.getaddrinfo("fe80::1%3", NULL, &hints, &res) == 0 && res && res->ai_family == AF_INET6_ && res->ai_addrlen == 28 && res->ai_addr[8] == 0xFE &&
          res->ai_addr[23] == 1 && mg_rd32(res->ai_addr + 24) == 3);
    if (res) N.freeaddrinfo(res);
    /* Wildcard and loopback when no name is given. */
    res = NULL;
    hints.ai_family = AF_INET_;
    hints.ai_flags = AI_PASSIVE_;
    CHECK(N.getaddrinfo(NULL, "5000", &hints, &res) == 0 && res && mg_rd32(res->ai_addr + 4) == 0 && port_of(res->ai_addr) == 5000 && !res->ai_next);
    if (res) N.freeaddrinfo(res);
    /* What is refused, with bionic's numbers. */
    hints.ai_flags = AI_NUMERICHOST_;
    res = NULL;
    CHECK_INT(N.getaddrinfo("localhost", NULL, &hints, &res), EAI_NONAME_);
    hints.ai_flags = 0x800;
    CHECK_INT(N.getaddrinfo("localhost", NULL, &hints, &res), EAI_BADFLAGS_);
    hints.ai_flags = 0;
    CHECK_INT(N.getaddrinfo("localhost", "no-such-service", &hints, &res), EAI_SERVICE_);
    CHECK(!strcmp(N.gai_strerror(EAI_NONAME_), "Name or service not known") && res == NULL);
    /* getnameinfo: numbers, and the name of the loopback without asking anyone. */
    sa4(sa, k_lo4, 443);
    CHECK(N.getnameinfo(sa, 16, host, sizeof(host), serv, sizeof(serv), NI_NUMERICHOST_ | NI_NUMERICSERV_) == 0 && !strcmp(host, "127.0.0.1") && !strcmp(serv, "443"));
    CHECK(N.getnameinfo(sa, 16, host, sizeof(host), serv, sizeof(serv), NI_NAMEREQD_) == 0 && !strcmp(host, "localhost") && !strcmp(serv, "https"));
    /* Text and back, as bionic writes it. */
    CHECK(N.inet_pton(AF_INET6_, "2001:db8::1", a6) == 1 && a6[0] == 0x20 && a6[1] == 0x01 && a6[15] == 1);
    CHECK(N.inet_ntop(AF_INET6_, a6, text, sizeof(text)) && !strcmp(text, "2001:db8::1"));
    CHECK(N.inet_pton(AF_INET6_, "::ffff:1.2.3.4", a6) == 1 && N.inet_ntop(AF_INET6_, a6, text, sizeof(text)) && !strcmp(text, "::ffff:1.2.3.4"));
    CHECK(N.inet_pton(AF_INET6_, "1:0:0:2:0:0:0:3", a6) == 1 && N.inet_ntop(AF_INET6_, a6, text, sizeof(text)) && !strcmp(text, "1:0:0:2::3"));
    CHECK(N.inet_pton(AF_INET6_, "::", a6) == 1 && N.inet_ntop(AF_INET6_, a6, text, sizeof(text)) && !strcmp(text, "::"));
    CHECK(N.inet_pton(AF_INET6_, "::1", a6) == 1 && N.inet_ntop(AF_INET6_, a6, text, sizeof(text)) && !strcmp(text, "::1"));
    CHECK(N.inet_pton(AF_INET6_, "1:::2", a6) == 0 && N.inet_pton(AF_INET6_, "12345::", a6) == 0 && N.inet_pton(AF_INET6_, "1:2:3:4:5:6:7:8:9", a6) == 0);
    CHECK(N.inet_pton(AF_INET_, "10.20.30.40", a4) == 1 && a4[0] == 10 && a4[3] == 40 && N.inet_pton(AF_INET_, "1.2.3", a4) == 0 && N.inet_pton(AF_INET_, "01.2.3.4", a4) == 0);
    CHECK(N.inet_pton(99, "1.2.3.4", a4) == -1 && err() == GE_AFNOSUPPORT);
    CHECK(N.inet_ntop(AF_INET6_, a6, text, 3) == NULL && err() == GE_NOSPC);
    CHECK(N.inet_aton("127.1", &v4) == 1 && ((const u8 *)&v4)[0] == 127 && ((const u8 *)&v4)[3] == 1);
    /* gethostbyname, for old code. */
    h = N.gethostbyname("localhost");
    CHECK(h && h->h_addrtype == AF_INET_ && h->h_length == 4 && h->h_addr_list[0] && !memcmp(h->h_addr_list[0], k_lo4, 4) && !h->h_addr_list[1] && !strcmp(h->h_name, "localhost"));
}

/* ---------------------------------------------- Android's DnsResolver (libandroid) */

#define NET_HANDLE_ 0x00000064cafed00dull       /* Android's handle of netId 100, Megler's one network */
enum { ENONET_ = 64, EMSGSIZE_ = 90, EINVAL_ = 22, EBADF_ = 9, EAI_SYSTEM_ = 11, NS_A_ = 1, NS_AAAA_ = 28, NS_HTTPS_ = 65, NS_IN_ = 1 };

static struct {
    int (*nquery)(u64, const char *, int, int, u32);
    int (*nsend)(u64, const u8 *, size_t, u32);
    int (*nresult)(int, int *, u8 *, size_t);
    void (*cancel)(int);
    int (*getaddrinfofornetwork)(u64, const char *, const char *, const t_addrinfo *, t_addrinfo **);
    int (*setsocknetwork)(u64, int);
    int (*setprocnetwork)(u64);
    int (*getprocnetwork)(u64 *);
} R;

/* An answer read as Chrome's parser reads it: its header, and whether its question is `name` (labels on the wire) of `type`. */
typedef struct t_dns {
    u32 id, flags, qd, an, ns, ar, qtype, qclass, at;   /* `at`: where the answers begin */
    bool question_ok;
} t_dns;

static u32 be16(const u8 *p) { return ((u32)p[0] << 8) | p[1]; }

static t_dns dns_read(const u8 *m, int n, const u8 *name, u32 name_len)
{
    t_dns d;
    memset(&d, 0, sizeof(d));
    if (n < 12) return d;
    d.id = be16(m);
    d.flags = be16(m + 2);
    d.qd = be16(m + 4);
    d.an = be16(m + 6);
    d.ns = be16(m + 8);
    d.ar = be16(m + 10);
    if ((u32)n >= 12 + name_len + 4) {
        d.question_ok = !memcmp(m + 12, name, name_len);
        d.qtype = be16(m + 12 + name_len);
        d.qclass = be16(m + 14 + name_len);
        d.at = 12 + name_len + 4;
    }
    return d;
}

/* Waits for the query's descriptor as an app's event loop does (poll), up to 20 seconds: whether it became readable. */
static bool dns_ready(int fd)
{
    mg_pollfd p;
    p.fd = fd;
    p.events = POLLIN_;
    p.revents = 0;
    return N.poll(&p, 1, 20000) == 1 && (p.revents & POLLIN_);
}

static const u8 k_localhost_wire[] = { 9, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', 0 };

static void test_dns_resolver(void)
{
    static const char *const names[] = { "android_res_nquery", "android_res_nsend", "android_res_nresult", "android_res_cancel",
                                         "android_getaddrinfofornetwork", "android_setsocknetwork", "android_setprocnetwork", "android_getprocnetwork" };
    void **slot = (void **)&R;
    u8 ans[1024], *made = NULL;
    t_dns d;
    t_addrinfo *res = NULL;
    u64 handle = 1;
    size_t i;
    int fd, rcode, n, k, ep, s;
    bool found = false;
    say("network: Android's DnsResolver (android_res_nquery, nsend, nresult, cancel) and the multinetwork calls");
    for (i = 0; i < MG_COUNT(names); i++) {
        slot[i] = mg_bionic_find(names[i]);
        CHECK(slot[i] != NULL);
        if (!slot[i]) return;
    }
    /* An A query of "localhost", as Chrome makes it: a descriptor at once, readable once Windows (or Linux) has answered,
       then the answer as a DNS server writes it -- recursion desired and available, the question echoed, 127.0.0.1 among
       its A records, each with its TTL. The descriptor is closed by nresult. */
    fd = R.nquery(0, "localhost", NS_IN_, NS_A_, 0);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(dns_ready(fd));
        rcode = -1;
        n = R.nresult(fd, &rcode, ans, sizeof(ans));
        CHECK(n > 12);
        CHECK_INT(rcode, 0);
        d = dns_read(ans, n, k_localhost_wire, sizeof(k_localhost_wire));
        CHECK_INT(d.flags, 0x8180);
        CHECK(d.qd == 1 && d.question_ok && d.qtype == NS_A_ && d.qclass == NS_IN_ && d.an >= 1 && !d.ns && !d.ar);
        for (k = 0, i = d.at; k < (int)d.an && i + 12 <= (size_t)n; k++) {
            u32 len = be16(ans + i + 10);
            CHECK(be16(ans + i) == 0xC00C && be16(ans + i + 2) == NS_A_ && be16(ans + i + 4) == NS_IN_ && be16(ans + i + 8) == 60 && len == 4);
            if (len == 4 && !memcmp(ans + i + 12, k_lo4, 4)) found = true;
            i += 12 + len;
        }
        CHECK(found && i == (size_t)n);
        CHECK(N.fcntl(fd, F_GETFD_, 0) == -1 && err() == EBADF_);
    }
    /* HTTPS (type 65), which Windows' resolver cannot be asked: NOERROR and no records, the name being there. Waited for
       with epoll, edge-triggered, as Chrome's message pump waits; Android's handle of the network named. */
    fd = R.nquery(NET_HANDLE_, "localhost.", NS_IN_, NS_HTTPS_, 0);
    ep = N.epoll_create1(0);
    CHECK(fd >= 0 && ep >= 0);
    if (fd >= 0 && ep >= 0) {
        t_epoll_event ev, got[2];
        ev.events = EPOLLIN_ | (u32)EPOLLET_;
        ev.data = 77;
        CHECK(N.epoll_ctl(ep, EPOLL_CTL_ADD_, fd, &ev) == 0);
        CHECK(N.epoll_wait(ep, got, 2, 20000) == 1 && got[0].data == 77 && (got[0].events & EPOLLIN_));
        rcode = -1;
        n = R.nresult(fd, &rcode, ans, sizeof(ans));
        d = dns_read(ans, n, k_localhost_wire, sizeof(k_localhost_wire));
        CHECK(n == 12 + (int)sizeof(k_localhost_wire) + 4 && rcode == 0 && d.question_ok && d.qtype == NS_HTTPS_ && d.an == 0 && (d.flags & 0xF) == 0);
    }
    if (ep >= 0) N.close(ep);
    /* nresult straight after nquery: it waits for the answer. */
    fd = R.nquery(0, "localhost", NS_IN_, NS_A_, 0);
    rcode = -1;
    CHECK(fd >= 0 && R.nresult(fd, &rcode, ans, sizeof(ans)) > 12 && rcode == 0);
    /* A query made by hand (nsend): its id, its flags (no recursion asked) and its name's letters come back as they went. */
    {
        static const u8 q[] = { 0x12, 0x34, 0x00, 0x00, 0, 1, 0, 0, 0, 0, 0, 0, 9, 'L', 'o', 'c', 'a', 'l', 'H', 'o', 's', 't', 0, 0, NS_A_, 0, NS_IN_ };
        fd = R.nsend(0, q, sizeof(q), 0);
        CHECK(fd >= 0 && dns_ready(fd));
        rcode = -1;
        n = fd >= 0 ? R.nresult(fd, &rcode, ans, sizeof(ans)) : -1;
        d = dns_read(ans, n, q + 12, 11);
        CHECK(n > 12 && rcode == 0 && d.id == 0x1234 && d.flags == 0x8080 && d.question_ok && d.an >= 1);
    }
    /* What is no query is answered -EINVAL through the descriptor, as DnsResolver answers it; a buffer too small, -EMSGSIZE. */
    fd = R.nsend(0, (const u8 *)"\x01\x02\x03", 3, 0);
    CHECK(fd >= 0 && dns_ready(fd) && R.nresult(fd, &rcode, ans, sizeof(ans)) == -EINVAL_);
    fd = R.nquery(0, "localhost", NS_IN_, NS_A_, 0);
    CHECK(fd >= 0 && R.nresult(fd, &rcode, ans, 20) == -EMSGSIZE_);
    /* What libandroid refuses before anything is asked: a handle that is none, a name with no form on the wire. */
    CHECK_INT(R.nquery(100, "localhost", NS_IN_, NS_A_, 0), -ENONET_);
    CHECK_INT(R.nquery(0, "a.0123456789012345678901234567890123456789012345678901234567890123.b", NS_IN_, NS_A_, 0), -EMSGSIZE_);
    CHECK_INT(R.nquery(0, "a..b", NS_IN_, NS_A_, 0), -EMSGSIZE_);
    /* Cancelled at once, many times over: the descriptor goes, and the lookups end on their own with nobody to read them. */
    for (k = 0; k < 24; k++) {
        fd = R.nquery(0, "localhost", NS_IN_, k & 1 ? NS_AAAA_ : NS_A_, 0);
        CHECK(fd >= 0);
        if (fd < 0) break;
        R.cancel(fd);
        CHECK(N.fcntl(fd, F_GETFD_, 0) == -1 && err() == EBADF_);
    }
    /* A name no resolver knows (.invalid, RFC 6761): NXDOMAIN, where this machine's resolver says so (without a network,
       Linux's says it cannot tell: SERVFAIL, said and not counted). */
    fd = R.nquery(0, "megler-no-such-name.invalid", NS_IN_, NS_A_, 0);
    CHECK(fd >= 0);
    if (fd >= 0) {
        rcode = -1;
        n = R.nresult(fd, &rcode, ans, sizeof(ans));
        if (n > 12 && rcode == 2) say("network: (this machine's resolver could not tell whether megler-no-such-name.invalid exists: SERVFAIL, not counted)");
        else CHECK(n > 12 && rcode == 3 && be16(ans + 6) == 0 && (be16(ans + 2) & 0xF) == 3);
    }
    /* The answers to outcomes a resolver gives only now and then, made as the descriptor's are. */
    {
        static const u8 q4[] = { 0xAB, 0xCD, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0, 1, 'x', 0, 0, NS_A_, 0, NS_IN_ };
        static const u8 q6[] = { 0xAB, 0xCE, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0, 1, 'x', 0, 0, NS_AAAA_, 0, NS_IN_ };
        static const u8 qch[] = { 0xAB, 0xCF, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0, 1, 'x', 0, 0, NS_A_, 0, 3 };
        mg_sockaddr two[2];
        memset(two, 0, sizeof(two));
        two[0].family = MG_AF_INET6;
        two[0].addr[0] = 0x20;
        two[0].addr[15] = 7;
        two[1].family = MG_AF_INET;
        memcpy(two[1].addr, "\x0a\x00\x00\x05", 4);
        n = mg_net_dns_answer(q4, sizeof(q4), MG_EAI_NONAME, NULL, 0, &made, &rcode);
        CHECK(n == 19 && rcode == 3 && made && be16(made) == 0xABCD && be16(made + 2) == 0x8183 && be16(made + 6) == 0);
        free(made);
        n = mg_net_dns_answer(q4, sizeof(q4), MG_EAI_NODATA, NULL, 0, &made, &rcode);
        CHECK(n == 19 && rcode == 0 && made && be16(made + 6) == 0);
        free(made);
        n = mg_net_dns_answer(q4, sizeof(q4), MG_EAI_AGAIN, NULL, 0, &made, &rcode);
        CHECK(n == 19 && rcode == 2 && made && be16(made + 2) == 0x8182);
        free(made);
        /* Of Windows' addresses, an A query gets the IPv4 ones and an AAAA query the IPv6 ones. */
        n = mg_net_dns_answer(q4, sizeof(q4), MG_EAI_OK, two, 2, &made, &rcode);
        CHECK(n == 19 + 16 && rcode == 0 && made && be16(made + 6) == 1 && be16(made + 19 + 2) == NS_A_ && !memcmp(made + 19 + 12, "\x0a\x00\x00\x05", 4));
        free(made);
        n = mg_net_dns_answer(q6, sizeof(q6), MG_EAI_OK, two, 2, &made, &rcode);
        CHECK(n == 19 + 28 && rcode == 0 && made && be16(made + 6) == 1 && be16(made + 19 + 2) == NS_AAAA_ && be16(made + 19 + 10) == 16 && made[19 + 12] == 0x20);
        free(made);
        /* A class other than IN is not answered: NOTIMP. */
        n = mg_net_dns_answer(qch, sizeof(qch), MG_EAI_OK, two, 2, &made, &rcode);
        CHECK(n == 19 && rcode == 4 && made && be16(made + 6) == 0);
        free(made);
        CHECK(mg_net_dns_answer(q4, 11, MG_EAI_OK, NULL, 0, &made, &rcode) == -1 && !made);
    }
    /* The multinetwork calls: Android's handle of the network and 0 are taken, anything else is EINVAL. */
    res = NULL;
    CHECK(R.getaddrinfofornetwork(NET_HANDLE_, "localhost", NULL, NULL, &res) == 0 && res);
    if (res) N.freeaddrinfo(res);
    res = NULL;
    CHECK(R.getaddrinfofornetwork(5, "localhost", NULL, NULL, &res) == EAI_SYSTEM_ && err() == EINVAL_ && !res);
    CHECK(R.getprocnetwork(&handle) == 0 && handle == 0);
    CHECK(R.setprocnetwork(NET_HANDLE_) == 0 && R.getprocnetwork(&handle) == 0 && handle == NET_HANDLE_);
    CHECK(R.setprocnetwork(7) == -1 && err() == EINVAL_ && R.setprocnetwork(0) == 0);
    s = N.socket(AF_INET_, SOCK_DGRAM_, 0);
    CHECK(s >= 0 && R.setsocknetwork(NET_HANDLE_, s) == 0 && R.setsocknetwork(3, s) == -1 && err() == EINVAL_);
    if (s >= 0) N.close(s);
    CHECK(R.setsocknetwork(0, s) == -1 && err() == EBADF_);
}

/* ------------------------------------------------------------- interfaces */

static void test_interfaces(void)
{
    t_ifaddrs *list = NULL, *f;
    u8 rq[40];                                       /* a struct ifreq: 32 bytes in 32-bit Android, 40 in 64-bit */
    char name[16];
    bool lo_link = false, lo_v4 = false;
    int s, count = 0;
    u32 index;
    say("network: getifaddrs, if_nametoindex and the ioctls that ask about an interface");
    CHECK(N.getifaddrs(&list) == 0 && list);
    for (f = list; f; f = f->ifa_next) {
        count++;
        if (strcmp(f->ifa_name, "lo")) continue;
        CHECK((f->ifa_flags & (IFF_UP_ | IFF_LOOPBACK_)) == (IFF_UP_ | IFF_LOOPBACK_));
        if (f->ifa_addr && mg_rd16(f->ifa_addr) == 17) lo_link = true;
        if (f->ifa_addr && mg_rd16(f->ifa_addr) == AF_INET_ && !memcmp(f->ifa_addr + 4, k_lo4, 4)) {
            lo_v4 = true;
            CHECK(f->ifa_netmask && mg_rd16(f->ifa_netmask) == AF_INET_ && f->ifa_netmask[4] == 255 && f->ifa_netmask[5] == 0);
        }
    }
    CHECK(lo_link && lo_v4);
    say("  %d entries; the loopback is lo, with 127.0.0.1", count);
    N.freeifaddrs(list);
    index = N.if_nametoindex("lo");
    CHECK(index > 0 && N.if_indextoname(index, name) && !strcmp(name, "lo"));
    CHECK(N.if_nametoindex("no-such0") == 0);
    s = N.socket(AF_INET_, SOCK_DGRAM_, 0);
    memset(rq, 0, sizeof(rq));
    mg_strlcpy((char *)rq, "lo", 16);
    CHECK(N.ioctl(s, SIOCGIFFLAGS_, rq) == 0 && (mg_rd16(rq + 16) & IFF_LOOPBACK_));
    CHECK(N.ioctl(s, SIOCGIFINDEX_, rq) == 0 && mg_rd32(rq + 16) == index);
    mg_strlcpy((char *)rq, "no-such0", 16);
    CHECK(N.ioctl(s, SIOCGIFFLAGS_, rq) == -1 && err() == GE_NODEV);
    N.close(s);
}

/* ----------------------------------------------------------- NETLINK_ROUTE */

/* The value of an attribute of a netlink message whose attributes begin at `from`, and its length: NULL when it has none of the type. */
static const u8 *nl_attr_of(const u8 *h, u32 from, u16 type, u32 *len)
{
    u32 end = mg_rd32(h), at = from;
    while (at + 4 <= end) {
        u32 n = mg_rd16(h + at);
        if (n < 4 || at + n > end) break;
        if (mg_rd16(h + at + 2) == type) {
            *len = n - 4;
            return h + at + 4;
        }
        at += (n + 3) & ~3u;
    }
    return NULL;
}

typedef struct nl_list {
    int count, datagrams;
    bool whole;                        /* every datagram and message of it was as the kernel's are, to the NLMSG_DONE */
    bool lo;                           /* the loopback was in it: its link, or 127.0.0.1/8 of the host's scope on it */
} nl_list;

/*
 * A list asked for as Dart's dart:io asks (a struct nlmsghdr and a struct rtgenmsg, 17 bytes said and 20 sent, NLM_F_REQUEST |
 * NLM_F_ROOT) and read as it reads: datagram after datagram into 2048 bytes until NLMSG_DONE. Every message is of the
 * list (NLM_F_MULTI), has the request's sequence number and the socket's port, and comes from the kernel, port 0.
 */
static nl_list netlink_list(int s, u16 type, u8 family, u32 seq, u32 pid, u32 lo_index)
{
    nl_list r;
    u8 rq[20], buf[2048], from[16];
    bool done = false;
    int guard;
    memset(&r, 0, sizeof(r));
    r.whole = true;
    memset(rq, 0, sizeof(rq));
    mg_wr32(rq, 17);
    mg_wr16(rq + 4, type);
    mg_wr16(rq + 6, 0x101);
    mg_wr32(rq + 8, seq);
    rq[16] = family;
    if (N.send(s, rq, sizeof(rq), 0) != (i32)sizeof(rq)) r.whole = false;
    for (guard = 0; guard < 64 && !done && r.whole; guard++) {
        u32 from_len = sizeof(from), at = 0;
        /* (How long the next datagram is, as a reader that sizes its buffer first asks: MSG_PEEK | MSG_TRUNC.) */
        i32 size = N.recv(s, buf, 16, MSG_PEEK_ | MSG_TRUNC_ | MSG_DONTWAIT_);
        i32 n = N.recvfrom(s, buf, sizeof(buf), MSG_DONTWAIT_, from, &from_len);
        if (n < 16 || size != n || from_len != 12 || mg_rd16(from) != AF_NETLINK_ || mg_rd32(from + 4) != 0) {
            r.whole = false;
            break;
        }
        r.datagrams++;
        while (at + 16 <= (u32)n && !done) {
            const u8 *h = buf + at, *v;
            u32 len = mg_rd32(h), vlen = 0;
            u16 t = mg_rd16(h + 4);
            if (len < 16 || len > (u32)n - at || !(mg_rd16(h + 6) & 2) || mg_rd32(h + 8) != seq || mg_rd32(h + 12) != pid) {
                r.whole = false;
                break;
            }
            if (t == 3) {                            /* NLMSG_DONE */
                done = true;
            } else if (t != type - 2) {              /* RTM_NEWLINK, RTM_NEWADDR */
                r.whole = false;
            } else if (type == RTM_GETROUTE_) {
                /* A struct rtmsg: the family, the destination's prefix length...; RTA_OIF, attribute 4, the interface it goes by. */
                r.count++;
                v = nl_attr_of(h, 28, 4, &vlen);
                if (!v || vlen != 4 || (h[16] != AF_INET_ && h[16] != AF_INET6_) || (family && h[16] != family)) r.whole = false;
            } else if (type == RTM_GETLINK_) {
                /* A struct ifinfomsg: the hardware's type at 2, the index at 4, the flags at 8; IFLA_IFNAME is attribute 3. */
                r.count++;
                v = nl_attr_of(h, 32, 3, &vlen);
                if (!v) r.whole = false;
                else if (vlen == 3 && !memcmp(v, "lo", 3)) r.lo = mg_rd16(h + 18) == 772 && mg_rd32(h + 20) == lo_index && (mg_rd32(h + 24) & IFF_LOOPBACK_);
            } else {
                /* A struct ifaddrmsg: the family, the prefix's length, flags, the scope, the index; IFA_ADDRESS is attribute 1. */
                r.count++;
                v = nl_attr_of(h, 24, 1, &vlen);
                if (!v || vlen != (h[16] == AF_INET_ ? 4u : 16u) || (family && h[16] != family)) r.whole = false;
                else if (h[16] == AF_INET_ && !memcmp(v, k_lo4, 4)) r.lo = h[17] == 8 && h[19] == 254 && mg_rd32(h + 20) == lo_index;
            }
            at += (len + 3) & ~3u;
        }
    }
    if (!done) r.whole = false;
    return r;
}

/*
 * The route to one IPv4 address (RTM_GETROUTE without NLM_F_DUMP: a struct rtmsg and RTA_DST, as Gecko's NetlinkService
 * asks for 8.8.8.8 to know whether the link is up), with NLM_F_ACK or not: the RTM_NEWROUTE, its type and RTA_OIF and
 * RTA_PREFSRC (its interface's index and source address: *oif, *src), then the acknowledgement asked for. Or the
 * NLMSG_ERROR: its errno, negative, in *error. Whether the answer was whole.
 */
static bool netlink_route(int s, const u8 *dst, bool ack, u32 seq, u32 pid, int *error, u8 *type, u32 *oif, u8 *src)
{
    u8 rq[36], buf[256];
    const u8 *v;
    u32 vlen = 0;
    i32 n;
    *error = 0;
    *type = 0;
    *oif = 0;
    memset(src, 0, 4);
    memset(rq, 0, sizeof(rq));
    mg_wr32(rq, 36);
    mg_wr16(rq + 4, RTM_GETROUTE_);
    mg_wr16(rq + 6, ack ? 5 : 1);
    mg_wr32(rq + 8, seq);
    rq[16] = AF_INET_;
    rq[17] = 32;
    mg_wr16(rq + 28, 8);
    mg_wr16(rq + 30, 1);                                     /* RTA_DST */
    memcpy(rq + 32, dst, 4);
    if (N.send(s, rq, sizeof(rq), 0) != (i32)sizeof(rq)) return false;
    n = N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_);
    if (n < 20 || mg_rd32(buf) != (u32)n || mg_rd32(buf + 8) != seq || mg_rd32(buf + 12) != pid) return false;
    if (mg_rd16(buf + 4) == 2) {                             /* NLMSG_ERROR */
        *error = (i32)mg_rd32(buf + 16);
        return n == 56 && !memcmp(buf + 20, rq, sizeof(rq)) && N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_) == -1 && err() == GE_AGAIN;
    }
    if (mg_rd16(buf + 4) != 24 || n < 28 || buf[16] != AF_INET_ || buf[17] != 32 || (mg_rd16(buf + 6) & 2)) return false;   /* RTM_NEWROUTE, alone */
    *type = buf[23];
    v = nl_attr_of(buf, 28, 1, &vlen);                       /* RTA_DST: the address asked for */
    if (!v || vlen != 4 || memcmp(v, dst, 4)) return false;
    v = nl_attr_of(buf, 28, 4, &vlen);                       /* RTA_OIF */
    if (!v || vlen != 4) return false;
    *oif = mg_rd32(v);
    v = nl_attr_of(buf, 28, 7, &vlen);                       /* RTA_PREFSRC */
    if (!v || vlen != 4) return false;
    memcpy(src, v, 4);
    if (ack) {
        n = N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_);
        if (n != 36 || mg_rd16(buf + 4) != 2 || mg_rd32(buf + 16) != 0 || mg_rd32(buf + 8) != seq) return false;
    }
    return N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_) == -1 && err() == GE_AGAIN;
}

/*
 * A socket of AF_NETLINK, NETLINK_ROUTE: the lists of links and of addresses that a program asks Linux's kernel for
 * itself where it has no getifaddrs -- Dart's dart:io (NetworkInterface.list of a Flutter app: LocalSend failed "listing
 * interfaces" and never learnt its address), Go's net.Interfaces. They are getifaddrs' lists. And the routes, as far as
 * the interfaces tell them: Firefox's Gecko takes the link to be down unless the route to 8.8.8.8 (or Google's IPv6 name
 * server) is answered, and opened no site (report #155).
 */
static void test_netlink(void)
{
    int (*getpid_)(void) = (int (*)(void))mg_bionic_find("getpid");
    static const u8 k_google4[4] = { 8, 8, 8, 8 };
    t_ifaddrs *list = NULL, *f;
    u8 sa[16], rq[32], buf[256], src[4], rtype;
    mg_pollfd p;
    nl_list links, addrs, v4, routes;
    int s, s2, n_links = 0, n_addrs = 0, n_v4 = 0, n_v4_nets = 0, v = 0, error;
    u32 len, pid, pid2, lo = N.if_nametoindex("lo"), oif, out_if[16];
    int n_out = 0, i;
    bool out_src = false;
    i32 n;
    say("network: a socket of AF_NETLINK, NETLINK_ROUTE: the kernel's lists of links and of addresses, which Dart and Go ask for themselves");
    CHECK(N.getifaddrs(&list) == 0);
    for (f = list; f; f = f->ifa_next) {
        int family = f->ifa_addr ? mg_rd16(f->ifa_addr) : 0;
        if (family == 17) n_links++;
        if (family == AF_INET_ || family == AF_INET6_) n_addrs++;
        if (family == AF_INET_) n_v4++;
        /* An IPv4 address of an interface that is up and running, not the loopback's: its network has a route, and one that reaches beyond its link (not
           127/8, not 169.254/16) makes its interface one that a route to anywhere may go by. */
        if (family == AF_INET_ && (f->ifa_flags & (IFF_UP_ | 0x40 /* IFF_RUNNING */)) == (IFF_UP_ | 0x40) && !(f->ifa_flags & IFF_LOOPBACK_)) {
            const u8 *a = f->ifa_addr + 4;
            n_v4_nets++;
            if (a[0] != 127 && a[0] != 0 && !(a[0] == 169 && a[1] == 254) && n_out < 16) out_if[n_out++] = N.if_nametoindex(f->ifa_name);
        }
    }
    N.freeifaddrs(list);
    /* NETLINK_ROUTE alone is an app's (Android's policy refuses it the others), and a netlink socket is never a stream. */
    CHECK(N.socket(AF_NETLINK_, SOCK_RAW_, 15 /* NETLINK_KOBJECT_UEVENT */) == -1 && err() == GE_ACCES);
    CHECK(N.socket(AF_NETLINK_, SOCK_STREAM_, 0) == -1 && err() == GE_SOCKTNOSUPPORT);
    s = N.socket(AF_NETLINK_, SOCK_RAW_ | SOCK_CLOEXEC_, 0);
    CHECK(s >= 0);
    if (s < 0) return;
    /* Bound to no port of its choosing it has the process's id for one (Go compares each answer's port with what getsockname says); a second socket has another. */
    memset(sa, 0, sizeof(sa));
    mg_wr16(sa, AF_NETLINK_);
    CHECK(N.bind(s, sa, 12) == 0);
    memset(sa, 0xEE, sizeof(sa));
    len = sizeof(sa);
    CHECK(N.getsockname(s, sa, &len) == 0 && len == 12 && mg_rd16(sa) == AF_NETLINK_ && mg_rd32(sa + 8) == 0);
    pid = mg_rd32(sa + 4);
    CHECK(getpid_ && pid == (u32)getpid_());
    s2 = N.socket(AF_NETLINK_, SOCK_DGRAM_, 0);
    len = sizeof(sa);
    CHECK(s2 >= 0 && N.getsockname(s2, sa, &len) == 0);
    pid2 = mg_rd32(sa + 4);
    CHECK(pid2 && pid2 != pid);
    memset(sa, 0xEE, sizeof(sa));
    len = sizeof(sa);
    CHECK(N.getpeername(s, sa, &len) == 0 && len == 12 && mg_rd16(sa) == AF_NETLINK_ && mg_rd32(sa + 4) == 0);
    len = sizeof(v);
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_DOMAIN_, &v, &len) == 0 && v == AF_NETLINK_);
    len = sizeof(v);
    CHECK(N.getsockopt(s, SOL_SOCKET_, SO_TYPE_, &v, &len) == 0 && v == SOCK_RAW_);
    v = 1;
    CHECK(N.setsockopt(s, 270 /* SOL_NETLINK */, 1 /* NETLINK_ADD_MEMBERSHIP */, &v, sizeof(v)) == 0);
    /* Nothing to read until something was asked. */
    p.fd = s;
    p.events = POLLIN_ | POLLOUT_;
    p.revents = 0;
    CHECK(N.poll(&p, 1, 0) == 1 && (p.revents & (POLLIN_ | POLLOUT_ | POLLHUP_)) == POLLOUT_);
    CHECK(N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_) == -1 && err() == GE_AGAIN);
    /* The lists: every interface getifaddrs has as a link, every address of IPv4 and IPv6 it has; IPv4's alone when the request names that family. */
    links = netlink_list(s, RTM_GETLINK_, 0, 7, pid, lo);
    CHECK(links.whole && links.lo);
    CHECK_INT(links.count, n_links);
    addrs = netlink_list(s, RTM_GETADDR_, 0, 8, pid, lo);
    CHECK(addrs.whole && addrs.lo);
    CHECK_INT(addrs.count, n_addrs);
    v4 = netlink_list(s2, RTM_GETADDR_, AF_INET_, 9, pid2, lo);
    CHECK(v4.whole && v4.lo);
    CHECK_INT(v4.count, n_v4);
    CHECK(N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_) == -1 && err() == GE_AGAIN);
    /*
     * The routes. One to the machine's own address goes by the loopback (RTN_LOCAL), from that address; one to 8.8.8.8 by an
     * interface whose address reaches beyond its link, from its address there -- else, with no such interface, ENETUNREACH,
     * as Linux answers with no default route. Asked with NLM_F_ACK, the route then the acknowledgement. The list of IPv4's
     * routes: a route for each interface's network, and the default one where there is a default interface.
     */
    CHECK(netlink_route(s, k_lo4, false, 20, pid, &error, &rtype, &oif, src));
    CHECK(error == 0 && rtype == 2 && oif == lo && !memcmp(src, k_lo4, 4));
    CHECK(netlink_route(s, k_google4, true, 21, pid, &error, &rtype, &oif, src));
    if (n_out) {
        CHECK(error == 0 && rtype == 1);
        for (i = 0; i < n_out; i++)
            if (out_if[i] == oif) out_src = true;
        CHECK(out_src);
        /* The source is an address of that interface. */
        out_src = false;
        CHECK(N.getifaddrs(&list) == 0);
        for (f = list; f; f = f->ifa_next)
            if (f->ifa_addr && mg_rd16(f->ifa_addr) == AF_INET_ && N.if_nametoindex(f->ifa_name) == oif && !memcmp(f->ifa_addr + 4, src, 4)) out_src = true;
        N.freeifaddrs(list);
        CHECK(out_src);
    } else {
        CHECK_INT(error, -GE_NETUNREACH);
    }
    routes = netlink_list(s, RTM_GETROUTE_, AF_INET_, 22, pid, lo);
    CHECK(routes.whole);
    CHECK(routes.count >= (n_v4_nets ? 1 : 0) + (n_out ? 1 : 0));
    CHECK(N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_) == -1 && err() == GE_AGAIN);
    /*
     * What is not answered is refused as the kernel refuses, with NLMSG_ERROR: the errno, negative, and the request. The
     * list of neighbours (RTM_GETNEIGH, a struct ndmsg of 12 bytes) is EOPNOTSUPP here; making a link (RTM_NEWLINK) is EPERM.
     */
    memset(rq, 0, sizeof(rq));
    mg_wr32(rq, 28);
    mg_wr16(rq + 4, 30);
    mg_wr16(rq + 6, 0x301);
    mg_wr32(rq + 8, 10);
    CHECK_INT(N.send(s, rq, 28, 0), 28);
    memset(buf, 0, sizeof(buf));
    n = N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_);
    CHECK_INT(n, 48);
    CHECK(mg_rd32(buf) == 48 && mg_rd16(buf + 4) == 2 && (i32)mg_rd32(buf + 16) == -GE_OPNOTSUPP && mg_rd32(buf + 8) == 10 && mg_rd32(buf + 12) == pid);
    CHECK(!memcmp(buf + 20, rq, 28));
    mg_wr32(rq, 32);
    mg_wr16(rq + 4, 16);
    mg_wr16(rq + 6, 5);                              /* NLM_F_REQUEST | NLM_F_ACK */
    mg_wr32(rq + 8, 11);
    CHECK_INT(N.send(s, rq, 32, 0), 32);
    memset(buf, 0, sizeof(buf));
    n = N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_);
    CHECK_INT(n, 52);
    CHECK(mg_rd16(buf + 4) == 2 && (i32)mg_rd32(buf + 16) == -GE_PERM && mg_rd32(buf + 8) == 11);
    /* The kernel, port 0, is the one an app may send to and connect to; another socket's port is not. */
    memset(sa, 0, sizeof(sa));
    mg_wr16(sa, AF_NETLINK_);
    mg_wr32(sa + 4, pid2);
    CHECK(N.sendto(s, rq, 32, 0, sa, 12) == -1 && err() == GE_PERM);
    CHECK(N.connect(s, sa, 12) == -1 && err() == GE_PERM);
    mg_wr32(sa + 4, 0);
    CHECK(N.connect(s, sa, 12) == 0);
    CHECK_INT(N.sendto(s, rq, 32, 0, sa, 12), 32);
    CHECK_INT(N.recv(s, buf, sizeof(buf), MSG_DONTWAIT_), 52);
    CHECK(N.recv(s2, buf, sizeof(buf), MSG_DONTWAIT_) == -1 && err() == GE_AGAIN);
    /* The process's id is the port of the next first socket, once this one is closed. */
    N.close(s);
    s = N.socket(AF_NETLINK_, SOCK_RAW_, 0);
    len = sizeof(sa);
    CHECK(s >= 0 && N.getsockname(s, sa, &len) == 0 && mg_rd32(sa + 4) == pid);
    N.close(s);
    N.close(s2);
    say("  %d links in %d datagrams, %d addresses in %d, %d of them IPv4's in %d, %d IPv4 routes; the route to 8.8.8.8 %s; the first socket's port is the process's id, %u",
        links.count, links.datagrams, addrs.count, addrs.datagrams, v4.count, v4.datagrams, routes.count, n_out ? "by an interface" : "none (no interface reaches beyond its link)",
        (unsigned)pid);
}

/* ------------------------------------------------- EINTR, and closing under a wait */

#if MG_HOST_ARM32
static volatile i32 g_sig_handled;
static void on_signal(int sig)
{
    (void)sig;
    mg_atomic_add(&g_sig_handled, 1);
}

typedef struct blocked_job {
    int fd;
    bool accept;
    mg_gthread *self;
    volatile i32 started;
    int result, error;
} blocked_job;

static void blocked_main(void *arg)
{
    blocked_job *j = (blocked_job *)arg;
    char buf[4];
    j->self = mg_gthread_self();
    mg_atomic_xchg(&j->started, 1);
    j->result = j->accept ? N.accept(j->fd, NULL, NULL) : N.recv(j->fd, buf, sizeof(buf), 0);
    j->error = err();
}

/*
 * A thread blocked in accept, or in a read, is sent a signal whose handler did
 * not ask for SA_RESTART: its call ends with EINTR. That is how libcore's
 * AsynchronousCloseMonitor gets a thread out of a socket that is being
 * closed, with signal 34, one of the real-time ones; the descriptor has by
 * then been made the end of a pair, as test_unix does.
 */
static void test_interrupted(void)
{
    t_sigaction sa, old;
    blocked_job job;
    mg_thread *t;
    u16 port = 0;
    int l = listener(false, &port), a, b, k;
    say("network: a thread blocked on a socket is sent signal 34: EINTR, as libcore's closing of a socket under it needs");
    memset(&sa, 0, sizeof(sa));
    sa.handler = (u32)(mg_addr)on_signal;
    CHECK(N.sigaction(34, &sa, &old) == 0);
    for (k = 0; k < 2; k++) {
        memset(&job, 0, sizeof(job));
        if (k == 0) {
            job.fd = l;
            job.accept = true;
        } else {
            CHECK(tcp_pair(&a, &b));
            job.fd = a;
        }
        g_sig_handled = 0;
        t = mg_thread_start(blocked_main, &job, 256 * 1024, "net-blocked");
        while (!job.started) mg_sleep_ns(1000000ull);
        mg_sleep_ns(100000000ull);
        CHECK_INT(mg_signal_send(job.self, 34), 0);
        mg_thread_join(t);
        CHECK(job.result == -1 && job.error == GE_INTR && g_sig_handled == 1);
        if (k == 1) {
            N.close(a);
            N.close(b);
        }
    }
    N.sigaction(34, &old, NULL);
    N.close(l);
}
#endif

/* ------------------------------------------------- the check for a phone
 *
 * The network as an app finds it, through the C library, a line for every
 * step: mg_net_check_run, which a phone runs (megler_net_check in megler.h), and
 * the tests run here without its part that goes to the internet.
 */

static bool g_check_quiet;
static int g_refused;

static void step_said(bool ok, int e, const char *fmt, ...)
{
    char text[400], why[40];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    t_checks++;
    if (!ok) t_failed++;
    snprintf(why, sizeof(why), " -- errno %d", e);
    if (!g_check_quiet || !ok) say("  %s %s%s", ok ? "ok  " : "FAIL", text, ok ? "" : why);
}

#define STEP(cond, ...)                    \
    do {                                   \
        bool ok_ = (cond);                 \
        int err_ = err();                  \
        step_said(ok_, err_, __VA_ARGS__); \
    } while (0)

static void noted(const char *fmt, ...)
{
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (!g_check_quiet) say("       %s", text);
}

/* Refused by the phone, not failed here: said plainly, and counted apart. */
static void refused_said(const char *fmt, ...)
{
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    t_checks++;
    g_refused++;
    say("  REFUSED BY THE PHONE %s", text);
}

/* Waits for `events` on one descriptor, up to `ms`: whether they came. */
static bool wait_for(int fd, int events, int ms)
{
    mg_pollfd p;
    p.fd = fd;
    p.events = (i16)events;
    return N.poll(&p, 1, ms) == 1 && (p.revents & events);
}

/* A connection, not blocking, given `ms` to be made: the descriptor, or -1 with errno. */
static int connect_within(const u8 *sa, u32 len, int ms)
{
    int s = N.socket(mg_rd16(sa), SOCK_STREAM_ | SOCK_NONBLOCK_, 0), v = 0;
    u32 vlen = 4;
    if (s < 0) return -1;
    if (N.connect(s, sa, len) != 0 && err() != GE_INPROGRESS) goto fail;
    if (!wait_for(s, POLLOUT_, ms)) {
        mg_set_errno(GE_TIMEDOUT);
        goto fail;
    }
    if (N.getsockopt(s, SOL_SOCKET_, SO_ERROR_, &v, &vlen) != 0) goto fail;
    if (v) {
        mg_set_errno(v);
        goto fail;
    }
    N.fcntl(s, F_SETFL_, 0);
    return s;
fail:
    v = err();
    N.close(s);
    mg_set_errno(v);
    return -1;
}

/* A line read up to its CR LF, waiting up to `ms`: its length, or -1. */
static int read_line(int fd, char *out, int cap, int ms)
{
    int n = 0;
    u64 end = now_ms() + (u64)ms;
    while (n < cap - 1) {
        u64 now = now_ms();
        i32 r;
        if (now >= end || !wait_for(fd, POLLIN_, (int)(end - now))) {
            mg_set_errno(GE_TIMEDOUT);
            return -1;
        }
        r = N.recv(fd, out + n, 1, 0);
        if (r <= 0) return -1;
        if (out[n] == '\n') break;
        n++;
    }
    out[n] = 0;
    if (n && out[n - 1] == '\r') out[--n] = 0;
    return n;
}

static void check_internet(const char *host, const char *path)
{
    t_addrinfo hints, *res = NULL, *ai;
    char line[200], request[300];
    int r, v4 = 0, v6 = 0, s = -1;
    u64 t0 = now_ms();
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM_;
    hints.ai_flags = AI_ADDRCONFIG_;
    r = N.getaddrinfo(host, "80", &hints, &res);
    for (ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET_) v4++;
        else v6++;
    }
    STEP(r == 0 && res, "%s resolves: %d IPv4 and %d IPv6 addresses, %d ms%s%s", host, v4, v6, (int)(now_ms() - t0), r ? " -- " : "", r ? N.gai_strerror(r) : "");
    for (ai = res; ai && s < 0; ai = ai->ai_next) {
        t0 = now_ms();
        s = connect_within(ai->ai_addr, ai->ai_addrlen, 10000);
        if (s < 0) noted("a connection over %s to port 80 failed (errno %d) after %d ms", ai->ai_family == AF_INET_ ? "IPv4" : "IPv6", err(), (int)(now_ms() - t0));
        else noted("connected over %s in %d ms", ai->ai_family == AF_INET_ ? "IPv4" : "IPv6", (int)(now_ms() - t0));
    }
    if (res) N.freeaddrinfo(res);
    STEP(s >= 0, "a TCP connection to %s, port 80", host);
    if (s < 0) return;
    snprintf(request, sizeof(request), "HEAD %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Megler\r\nConnection: close\r\n\r\n", path, host);
    t0 = now_ms();
    STEP(N.send(s, request, (u32)strlen(request), 0) == (i32)strlen(request), "a HEAD request for %s sent", path);
    r = read_line(s, line, sizeof(line), 10000);
    STEP(r > 0 && !strncmp(line, "HTTP/1.", 7), "the answer's status line: \"%s\", %d ms", r > 0 ? line : "", (int)(now_ms() - t0));
    N.close(s);
}

typedef struct serve_job {
    int listener;
    int result;
} serve_job;

/* The check's own server: one connection, one request line, one answer. */
static MG_HOSTCB void serve_main(void *arg)
{
    serve_job *j = (serve_job *)arg;
    char line[100];
    int c;
    j->result = -1;
    if (!wait_for(j->listener, POLLIN_, 5000)) return;
    c = N.accept(j->listener, NULL, NULL);
    if (c < 0) return;
    if (read_line(c, line, sizeof(line), 5000) > 0 && !strncmp(line, "HEAD / HTTP/1.", 14)) {
        static const char answer[] = "HTTP/1.0 200 OK\r\nServer: megler-net-check\r\n\r\n";
        /* The request read through to its blank line first: a socket closed with something unread in it is reset, and its answer lost. */
        while (read_line(c, line, sizeof(line), 5000) > 0) { }
        j->result = N.send(c, answer, sizeof(answer) - 1, 0) == (i32)(sizeof(answer) - 1) ? 0 : -1;
    }
    N.close(c);
}

static void check_loopback_tcp(void)
{
    serve_job job;
    mg_thread *t;
    char line[100];
    u8 sa[16];
    u16 port = 0;
    int l = listener(false, &port), s, e, r;
    STEP(l >= 0, "a TCP server of the check's own, listening on 127.0.0.1 port %u", (unsigned)port);
    if (l < 0) return;
    job.listener = l;
    job.result = -1;
    t = mg_thread_start(serve_main, &job, 256 * 1024, "net-check-server");
    s = connect_within(sa, sa4(sa, k_lo4, port), 5000);
    e = err();
    if (s < 0 && (e == GE_ACCES || e == GE_TIMEDOUT || e == GE_CONNREFUSED || e == GE_NETUNREACH || e == GE_PERM)) {
        refused_said("an app's connection to its own server on loopback (errno %d): this phone does not let an app reach itself over 127.0.0.1", e);
        mg_thread_join(t);
        N.close(l);
        return;
    }
    STEP(s >= 0, "connected to it");
    if (s >= 0) {
        static const char request[] = "HEAD / HTTP/1.0\r\n\r\n";
        STEP(N.send(s, request, sizeof(request) - 1, 0) == (i32)(sizeof(request) - 1), "a HEAD request sent to it");
        r = read_line(s, line, sizeof(line), 5000);
        STEP(r > 0 && !strcmp(line, "HTTP/1.0 200 OK"), "its answer: \"%s\"", r > 0 ? line : "");
        N.close(s);
    }
    mg_thread_join(t);
    STEP(job.result == 0, "and it read the request and answered");
    N.close(l);
}

static void check_loopback_udp(void)
{
    u8 sa_a[16], sa_b[16], from[16];
    char buf[16];
    u32 len, from_len = sizeof(from);
    int a = N.socket(AF_INET_, SOCK_DGRAM_, 0), b = N.socket(AF_INET_, SOCK_DGRAM_, 0);
    bool bound = a >= 0 && b >= 0 && N.bind(a, sa_a, sa4(sa_a, k_lo4, 0)) == 0 && N.bind(b, sa_b, sa4(sa_b, k_lo4, 0)) == 0;
    len = sizeof(sa_b);
    bound = bound && N.getsockname(b, sa_b, &len) == 0;
    STEP(bound, "two UDP sockets bound on 127.0.0.1");
    if (bound) {
        bool got;
        STEP(N.sendto(a, "ping", 4, 0, sa_b, 16) == 4, "a datagram sent from one to the other");
        got = wait_for(b, POLLIN_, 3000) && N.recvfrom(b, buf, sizeof(buf), 0, from, &from_len) == 4 && !memcmp(buf, "ping", 4);
        if (!got && err() != 0) refused_said("a datagram between two of an app's own sockets on loopback did not arrive (errno %d)", err());
        else if (!got) refused_said("a datagram between two of an app's own sockets on loopback did not arrive in 3 s");
        else {
            STEP(true, "it arrived, from the first one's port");
            STEP(N.sendto(b, "pong", 4, 0, from, from_len) == 4 && wait_for(a, POLLIN_, 3000) && N.recv(a, buf, sizeof(buf), 0) == 4 && !memcmp(buf, "pong", 4),
                 "and the answer came back");
        }
    }
    if (a >= 0) N.close(a);
    if (b >= 0) N.close(b);
}

static void check_loopback_refused(void)
{
    t_timeval timeout = { 5, 0 };
    u8 sa[28];
    u16 port = 0;
    int listener_fd = listener(false, &port), s;
    u32 len;
    u64 start;
    if (listener_fd < 0) {
        STEP(false, "reserve a loopback port to check refusal");
        return;
    }
    N.close(listener_fd);
    len = sa6(sa, k_mapped_lo, port);
    start = now_ms();
    s = connect_within(sa, len, 5000);
    STEP(s < 0 && err() == GE_CONNREFUSED, "non-blocking connect to a closed loopback port: refused in %d ms", (int)(now_ms() - start));
    if (s >= 0) N.close(s);

    s = N.socket(AF_INET6_, SOCK_STREAM_, 0);
    STEP(s >= 0, "an IPv6 TCP socket for an IPv4-mapped loopback address");
    if (s < 0) return;
    if (N.setsockopt(s, SOL_SOCKET_, SO_SNDTIMEO_, timeout, sizeof(timeout)) == 0) {
        start = now_ms();
        STEP(N.connect(s, sa, len) < 0 && err() == GE_CONNREFUSED,
             "blocking connect to a closed loopback port: refused in %d ms", (int)(now_ms() - start));
    } else {
        STEP(false, "set a test deadline on the loopback socket");
    }
    N.close(s);
}

static void check_interfaces(void)
{
    t_ifaddrs *list = NULL, *f, *g;
    char text[300];
    size_t at = 0;
    bool lo = false;
    STEP(N.getifaddrs(&list) == 0, "the interfaces are listed");
    text[0] = 0;
    for (f = list; f; f = f->ifa_next) {
        int addrs = 0;
        bool first = true;
        if (!f->ifa_addr || mg_rd16(f->ifa_addr) != 17) continue;
        for (g = list; g; g = g->ifa_next) {
            if (g == f && first) first = false;
            if (!strcmp(g->ifa_name, f->ifa_name) && g->ifa_addr && mg_rd16(g->ifa_addr) != 17) addrs++;
        }
        if (!strcmp(f->ifa_name, "lo")) lo = true;
        at += (size_t)snprintf(text + at, at < sizeof(text) ? sizeof(text) - at : 0, "%s%s (%d address%s%s)", at ? ", " : "", f->ifa_name, addrs, addrs == 1 ? "" : "es",
                               (f->ifa_flags & 0x41) == 0x41 ? ", up" : "");
        if (at >= sizeof(text)) break;
    }
    noted("%s", text);
    STEP(lo, "the loopback is among them, as lo");
    if (list) N.freeifaddrs(list);
}

int mg_net_check_run(const char *public_host, const char *path, mg_test_sink sink, void *user, int *checks, int *refused)
{
    int was_checks = t_checks, was_failed = t_failed, failed;
    mg_test_sink was_sink = t_sink;
    void *was_user = t_sink_user;
    t_sink = sink;
    t_sink_user = user;
    t_failed = 0;
    g_refused = 0;
    if (!libc_found()) {
        t_checks++;
        t_failed++;
        say("  FAIL the C library's network functions are not there: is the core started?");
    } else {
        t_addrinfo *res = NULL;
        STEP(N.getaddrinfo("localhost", NULL, NULL, &res) == 0 && res, "\"localhost\" resolves without asking the network");
        if (res) N.freeaddrinfo(res);
        check_interfaces();
        if (public_host) check_internet(public_host, path ? path : "/");
        else noted("(the internet is left out: no public name was given)");
        check_loopback_tcp();
        check_loopback_refused();
        check_loopback_udp();
    }
    failed = t_failed;
    if (checks) *checks += t_checks - was_checks;
    if (refused) *refused = g_refused;
    t_failed = was_failed + failed;
    t_sink = was_sink;
    t_sink_user = was_user;
    return failed;
}

/* ------------------------------------------------------------------- run */

int mg_net_tests_run(mg_test_sink sink, void *user, int *checks)
{
    int was_checks = t_checks, was_failed = t_failed, refused = 0;
    u8 sa[16];
    int probe, s;
    t_sink = sink;
    t_sink_user = user;
    t_checks = t_failed = 0;
    if (!libc_found()) {
        CHECK(libc_found());
        goto out;
    }
    /*
     * A phone may refuse an app its own loopback. There it is said once, and
     * what needs loopback left out, rather than counted as this layer's
     * failure; anywhere else (this PC, qemu) it is a failure.
     */
    {
        u16 port = 0;
        int e;
        probe = listener(false, &port);
        s = probe >= 0 ? connect_within(sa, sa4(sa, k_lo4, port), 3000) : -1;
        e = err();
        if (s < 0) {
            bool phone = !strcmp(mg_host_name(), "win32-arm");
            say("network: THIS HOST REFUSES AN APP ITS OWN LOOPBACK (errno %d): the tests that need it are left out%s", e, phone ? "" : ", and that is a failure here");
            if (!phone) CHECK(s >= 0);
            if (probe >= 0) N.close(probe);
            test_names();
            test_dns_resolver();
            test_interfaces();
            test_netlink();
            test_unix();
            test_unix_rights();
            goto out;
        }
        N.close(s);
        N.close(probe);
    }
    test_tcp_blocking(false);
    test_tcp_blocking(true);
    test_nonblocking_connect();
    test_accept_timeout();
    test_large(false);
    test_large(true);
    test_shutdown();
    test_udp();
    test_ping();
    test_options();
    test_descriptor();
    test_waiting();
    test_unix();
    test_unix_rights();
    test_names();
    test_dns_resolver();
    test_interfaces();
    test_netlink();
#if MG_HOST_ARM32
    test_interrupted();
#else
    say("network: (the test of a signal ending a wait on a socket needs a 32-bit host: sigaction's handler is 32 bits)");
#endif
    say("network: the check a phone runs, without the internet");
    g_check_quiet = true;
    {
        int before = t_failed;
        mg_net_check_run(NULL, NULL, t_sink, t_sink_user, NULL, &refused);
        g_check_quiet = false;
        CHECK_INT(t_failed - before, 0);
        CHECK_INT(refused, 0);
    }
out:
    if (checks) *checks += t_checks;
    {
        int failed = t_failed;
        t_checks = was_checks;
        t_failed = was_failed;
        return failed;
    }
}
