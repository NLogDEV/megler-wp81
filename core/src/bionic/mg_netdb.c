/*
 * Names and addresses, as Android's C library has them: getaddrinfo (and
 * android_getaddrinfofornet, which libcore's InetAddress goes through),
 * getnameinfo, the old gethostby* calls, addresses as text, services and
 * protocols by name, and the network interfaces (getifaddrs, if_nametoindex,
 * and the ioctls that ask about one, which java.net.NetworkInterface uses).
 *
 * Names are the host's resolver's to look up (GetAddrInfoW on Windows). What
 * needs no network is answered here: numbers, and "localhost", which Android
 * has in /system/etc/hosts as 127.0.0.1 (and ip6-localhost as ::1). A name the
 * resolver does not know is EAI_NODATA, as bionic's getaddrinfo has it for
 * every name its DNS answered without addresses, NXDOMAIN too ("No address
 * associated with hostname", what an app shows for a host it cannot reach);
 * EAI_NONAME is a number that is not one, or a name with AI_NUMERICHOST. The
 * results are bionic's structures: struct addrinfo has ai_canonname before
 * ai_addr there, the BSD order, which glibc's has the other way round.
 *
 * Interfaces are the host's (GetAdaptersAddresses on Windows) under the names
 * an Android phone gives them: lo, wlan0, eth0, rmnet0.
 *
 * And libandroid's networks and DNS queries (<android/multinetwork.h>:
 * android_res_nquery and its kin), answered from the same resolver; see that
 * section.
 */
#include "mg_net.h"

#include <stdio.h>

#include "mg_fd.h"

/* getaddrinfo's errors and flags (bionic's netdb.h) */
#define G_EAI_ADDRFAMILY 1
#define G_EAI_AGAIN 2
#define G_EAI_BADFLAGS 3
#define G_EAI_FAIL 4
#define G_EAI_FAMILY 5
#define G_EAI_MEMORY 6
#define G_EAI_NODATA 7
#define G_EAI_NONAME 8
#define G_EAI_SERVICE 9
#define G_EAI_SOCKTYPE 10
#define G_EAI_SYSTEM 11
#define G_EAI_BADHINTS 12
#define G_EAI_PROTOCOL 13
#define G_EAI_OVERFLOW 14

#define G_AI_PASSIVE 1
#define G_AI_CANONNAME 2
#define G_AI_NUMERICHOST 4
#define G_AI_NUMERICSERV 8
#define G_AI_ADDRCONFIG 0x400
#define G_AI_MASK (G_AI_PASSIVE | G_AI_CANONNAME | G_AI_NUMERICHOST | G_AI_NUMERICSERV | G_AI_ADDRCONFIG)

#define G_NI_NOFQDN 1
#define G_NI_NUMERICHOST 2
#define G_NI_NAMEREQD 4
#define G_NI_NUMERICSERV 8
#define G_NI_DGRAM 16

/* h_errno */
#define G_HOST_NOT_FOUND 1
#define G_TRY_AGAIN 2
#define G_NO_RECOVERY 3
#define G_NO_DATA 4

#define G_IFF_UP 0x1
#define G_IFF_BROADCAST 0x2
#define G_IFF_LOOPBACK 0x8
#define G_IFF_POINTOPOINT 0x10
#define G_IFF_RUNNING 0x40
#define G_IFF_NOARP 0x80
#define G_IFF_MULTICAST 0x1000
#define G_IFF_LOWER_UP 0x10000

/* Bionic's structures. Pointers are the host's own, which on the phone and under qemu are bionic's 32 bits. */
typedef struct g_addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    u32 ai_addrlen;
    char *ai_canonname;
    void *ai_addr;
    struct g_addrinfo *ai_next;
} g_addrinfo;

typedef struct g_hostent {
    char *h_name;
    char **h_aliases;
    int h_addrtype, h_length;
    char **h_addr_list;
} g_hostent;

typedef struct g_servent {
    char *s_name;
    char **s_aliases;
    int s_port;                        /* in the network's byte order */
    char *s_proto;
} g_servent;

typedef struct g_protoent {
    char *p_name;
    char **p_aliases;
    int p_proto;
} g_protoent;

typedef struct g_ifaddrs {
    struct g_ifaddrs *ifa_next;
    char *ifa_name;
    u32 ifa_flags;
    void *ifa_addr, *ifa_netmask;
    void *ifa_ifu;                     /* the broadcast address, or a point-to-point link's other end */
    void *ifa_data;
} g_ifaddrs;

typedef struct g_nameindex {
    u32 if_index;
    char *if_name;
} g_nameindex;

static MG_THREAD_LOCAL int t_h_errno;
static int *g_h_errno_ptr(void) { return &t_h_errno; }

/* ----------------------------------------------------- addresses as text */

static u32 g_htonl(u32 v) { return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24); }
static u16 g_htons(u16 v) { return (u16)((v >> 8) | (v << 8)); }

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* inet_pton's IPv4: exactly four decimal parts, none with a leading zero (as bionic's). */
static bool parse_v4(const char *s, u8 out[4])
{
    int part = 0, digits = 0;
    u32 v = 0;
    for (;; s++) {
        if (*s >= '0' && *s <= '9') {
            if (digits && !v) return false;
            v = v * 10 + (u32)(*s - '0');
            if (v > 255 || ++digits > 3) return false;
        } else if (*s == '.' || !*s) {
            if (!digits || part > 3) return false;
            out[part++] = (u8)v;
            v = 0;
            digits = 0;
            if (!*s) break;
        } else {
            return false;
        }
    }
    return part == 4;
}

/* inet_pton's IPv6, as the BIND resolver's (which bionic's is) reads it: groups of up to four hex digits, one "::", an IPv4 address at the end. */
static bool parse_v6(const char *src, u8 out[16])
{
    u8 tmp[16], *tp = tmp, *endp = tmp + 16, *gap = NULL;
    const char *token;
    int digits = 0;
    u32 v = 0;
    memset(tmp, 0, sizeof(tmp));
    if (*src == ':' && *++src != ':') return false;
    token = src;
    for (;;) {
        char c = *src++;
        int h;
        if (!c) break;
        if ((h = hexval(c)) >= 0) {
            v = (v << 4) | (u32)h;
            if (++digits > 4) return false;
            continue;
        }
        if (c == ':') {
            token = src;
            if (!digits) {
                if (gap) return false;
                gap = tp;
                continue;
            }
            if (!*src || tp + 2 > endp) return false;
            *tp++ = (u8)(v >> 8);
            *tp++ = (u8)v;
            digits = 0;
            v = 0;
            continue;
        }
        if (c == '.' && tp + 4 <= endp && parse_v4(token, tp)) {
            tp += 4;
            digits = 0;
            break;
        }
        return false;
    }
    if (digits) {
        if (tp + 2 > endp) return false;
        *tp++ = (u8)(v >> 8);
        *tp++ = (u8)v;
    }
    if (gap) {
        int n = (int)(tp - gap), i;
        if (tp == endp) return false;
        for (i = 1; i <= n; i++) {
            endp[-i] = gap[n - i];
            gap[n - i] = 0;
        }
        tp = endp;
    }
    if (tp != endp) return false;
    memcpy(out, tmp, 16);
    return true;
}

static int g_inet_pton(int family, const char *s, void *out)
{
    u8 a[16];
    if (family == G_AF_INET) {
        if (!s || !parse_v4(s, a)) return 0;
        memcpy(out, a, 4);
        return 1;
    }
    if (family == G_AF_INET6) {
        if (!s || !parse_v6(s, a)) return 0;
        memcpy(out, a, 16);
        return 1;
    }
    mg_set_errno(GE_AFNOSUPPORT);
    return -1;
}

/*
 * IPv6 as text the way bionic writes it (the BIND resolver's inet_ntop):
 * hexadecimal groups without leading zeros, the longest run of two or more
 * zero groups as "::", and an IPv4 address mapped (::ffff:a.b.c.d) or
 * compatible (::a.b.c.d) written as one.
 */
static void v6_text(const u8 *a, char *out)
{
    u16 w[8];
    int i, best = -1, best_len = 0, cur = -1, cur_len = 0;
    char *p = out;
    for (i = 0; i < 8; i++) w[i] = (u16)((a[2 * i] << 8) | a[2 * i + 1]);
    for (i = 0; i < 8; i++) {
        if (!w[i]) {
            if (cur < 0) {
                cur = i;
                cur_len = 1;
            } else {
                cur_len++;
            }
        } else if (cur >= 0) {
            if (cur_len > best_len) {
                best = cur;
                best_len = cur_len;
            }
            cur = -1;
        }
    }
    if (cur >= 0 && cur_len > best_len) {
        best = cur;
        best_len = cur_len;
    }
    if (best_len < 2) best = -1;
    for (i = 0; i < 8; i++) {
        if (best >= 0 && i >= best && i < best + best_len) {
            if (i == best) *p++ = ':';
            continue;
        }
        if (i) *p++ = ':';
        if (i == 6 && best == 0 && (best_len == 6 || (best_len == 7 && w[7] != 1) || (best_len == 5 && w[5] == 0xFFFF))) {
            p += sprintf(p, "%u.%u.%u.%u", a[12], a[13], a[14], a[15]);
            break;
        }
        p += sprintf(p, "%x", w[i]);
    }
    if (best >= 0 && best + best_len == 8) *p++ = ':';
    *p = 0;
}

static const char *g_inet_ntop(int family, const void *addr, char *out, u32 size)
{
    const u8 *a = (const u8 *)addr;
    char text[64];
    if (family == G_AF_INET) snprintf(text, sizeof(text), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
    else if (family == G_AF_INET6) v6_text(a, text);
    else {
        mg_set_errno(GE_AFNOSUPPORT);
        return NULL;
    }
    if (strlen(text) + 1 > size) {
        mg_set_errno(GE_NOSPC);
        return NULL;
    }
    strcpy(out, text);
    return out;
}

/* inet_aton: one to four parts, each decimal, octal (0...) or hexadecimal (0x...), the last filling what is left -- the old BSD forms. */
static int g_inet_aton(const char *s, u32 *out)
{
    u32 parts[4], v;
    int n = 0;
    if (!s) return 0;
    for (;;) {
        int base = 10, digits = 0;
        v = 0;
        if (*s == '0') {
            base = 8;
            if (s[1] == 'x' || s[1] == 'X') {
                base = 16;
                s += 2;
            }
        }
        for (;; s++) {
            int d = hexval(*s);
            if (d < 0 || d >= base) break;
            if (v > 0xFFFFFFFFu / (u32)base) return 0;
            v = v * (u32)base + (u32)d;
            digits++;
        }
        if (!digits && base != 8) return 0;
        if (n == 4) return 0;
        parts[n++] = v;
        if (*s == '.') {
            s++;
            continue;
        }
        if (*s && *s != ' ' && *s != '\t' && *s != '\n') return 0;
        break;
    }
    switch (n) {
    case 1: v = parts[0]; break;
    case 2:
        if (parts[0] > 0xFF || parts[1] > 0xFFFFFF) return 0;
        v = (parts[0] << 24) | parts[1];
        break;
    case 3:
        if (parts[0] > 0xFF || parts[1] > 0xFF || parts[2] > 0xFFFF) return 0;
        v = (parts[0] << 24) | (parts[1] << 16) | parts[2];
        break;
    default:
        if (parts[0] > 0xFF || parts[1] > 0xFF || parts[2] > 0xFF || parts[3] > 0xFF) return 0;
        v = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
        break;
    }
    if (out) *out = g_htonl(v);
    return 1;
}

static u32 g_inet_addr(const char *s)
{
    u32 v;
    return g_inet_aton(s, &v) ? v : 0xFFFFFFFFu;
}

static char *g_inet_ntoa(u32 in)
{
    static MG_THREAD_LOCAL char text[16];
    const u8 *a = (const u8 *)&in;
    snprintf(text, sizeof(text), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
    return text;
}

/* ------------------------------------------------- services and protocols */

static const struct {
    const char *name;
    u16 port;
    bool tcp, udp;
} k_services[] = {
    { "echo", 7, true, true }, { "discard", 9, true, true }, { "daytime", 13, true, true }, { "ftp-data", 20, true, false }, { "ftp", 21, true, false },
    { "ssh", 22, true, false }, { "telnet", 23, true, false }, { "smtp", 25, true, false }, { "time", 37, true, true }, { "domain", 53, true, true },
    { "bootps", 67, false, true }, { "bootpc", 68, false, true }, { "tftp", 69, false, true }, { "finger", 79, true, false }, { "http", 80, true, true },
    { "www", 80, true, true }, { "kerberos", 88, true, true }, { "pop3", 110, true, false }, { "sunrpc", 111, true, true }, { "nntp", 119, true, false },
    { "ntp", 123, true, true }, { "imap", 143, true, false }, { "snmp", 161, false, true }, { "ldap", 389, true, true }, { "https", 443, true, true },
    { "submission", 587, true, false }, { "ldaps", 636, true, false }, { "imaps", 993, true, false }, { "pop3s", 995, true, false },
    { "socks", 1080, true, true }, { "mysql", 3306, true, false }, { "sip", 5060, true, true }, { "xmpp-client", 5222, true, false },
    { "http-alt", 8080, true, false },
};

/* A service's port by its name for a socket type (0: either); -1 when there is none. */
static int service_port(const char *name, int socktype)
{
    size_t i;
    for (i = 0; i < MG_COUNT(k_services); i++)
        if (!strcmp(k_services[i].name, name) && (socktype != G_SOCK_DGRAM || k_services[i].udp) && (socktype != G_SOCK_STREAM || k_services[i].tcp))
            return k_services[i].port;
    return -1;
}

static const char *service_name(int port, bool udp)
{
    size_t i;
    for (i = 0; i < MG_COUNT(k_services); i++)
        if (k_services[i].port == port && (udp ? k_services[i].udp : k_services[i].tcp)) return k_services[i].name;
    return NULL;
}

static g_servent *servent_of(const char *name, int port, const char *proto)
{
    static MG_THREAD_LOCAL g_servent ent;
    static MG_THREAD_LOCAL char *aliases[1];
    static MG_THREAD_LOCAL char name_buf[32], proto_buf[4];
    mg_strlcpy(name_buf, name, sizeof(name_buf));
    mg_strlcpy(proto_buf, proto, sizeof(proto_buf));
    aliases[0] = NULL;
    ent.s_name = name_buf;
    ent.s_aliases = aliases;
    ent.s_port = g_htons((u16)port);
    ent.s_proto = proto_buf;
    return &ent;
}

static g_servent *g_getservbyname(const char *name, const char *proto)
{
    bool udp = proto && !strcmp(proto, "udp");
    int port = name ? service_port(name, proto ? (udp ? G_SOCK_DGRAM : G_SOCK_STREAM) : 0) : -1;
    return port < 0 ? NULL : servent_of(name, port, udp ? "udp" : "tcp");
}

static g_servent *g_getservbyport(int port_be, const char *proto)
{
    bool udp = proto && !strcmp(proto, "udp");
    const char *name = service_name(g_htons((u16)port_be), udp);
    return name ? servent_of(name, g_htons((u16)port_be), udp ? "udp" : "tcp") : NULL;
}

static const struct {
    const char *name;
    int number;
} k_protocols[] = { { "ip", 0 }, { "icmp", 1 }, { "tcp", 6 }, { "udp", 17 }, { "ipv6", 41 }, { "ipv6-icmp", 58 } };

static g_protoent *protoent_at(size_t i)
{
    static MG_THREAD_LOCAL g_protoent ent;
    static MG_THREAD_LOCAL char *aliases[1];
    aliases[0] = NULL;
    ent.p_name = (char *)k_protocols[i].name;
    ent.p_aliases = aliases;
    ent.p_proto = k_protocols[i].number;
    return &ent;
}

static g_protoent *g_getprotobyname(const char *name)
{
    size_t i;
    for (i = 0; name && i < MG_COUNT(k_protocols); i++)
        if (!strcmp(k_protocols[i].name, name)) return protoent_at(i);
    return NULL;
}

static g_protoent *g_getprotobynumber(int number)
{
    size_t i;
    for (i = 0; i < MG_COUNT(k_protocols); i++)
        if (k_protocols[i].number == number) return protoent_at(i);
    return NULL;
}

/* ------------------------------------------------------------- interfaces */

static bool is_loopback_v6(const u8 *a)
{
    static const u8 one[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    return !memcmp(a, one, 16);
}

int mg_net_interfaces_android(mg_gif **out)
{
    enum { MAX = 32 };
    mg_netif *host = (mg_netif *)mg_alloc(sizeof(mg_netif) * MAX);
    mg_gif *list;
    int n = mg_net_interfaces(host, MAX), kept = 0, pass, i, wlan = 0, eth = 0, rmnet = 0, ppp = 0, other = 0;
    *out = NULL;
    if (n < 0) {
        /* The host would not list them. The loopback is there all the same, and an app that lists interfaces at its start (java.net.NetworkInterface) had better find it than fail. */
        mg_note_once("network: the host would not list its network interfaces; an app is shown the loopback alone");
        memset(host, 0, sizeof(mg_netif));
        host[0].index = 1;
        host[0].kind = MG_IF_LOOPBACK;
        host[0].flags = MG_IFF_UP | MG_IFF_RUNNING;
        host[0].mtu = 65536;
        host[0].naddrs = 2;
        host[0].addrs[0].addr.family = MG_AF_INET;
        host[0].addrs[0].addr.addr[0] = 127;
        host[0].addrs[0].addr.addr[3] = 1;
        host[0].addrs[0].prefix = 8;
        host[0].addrs[1].addr.family = MG_AF_INET6;
        host[0].addrs[1].addr.addr[15] = 1;
        host[0].addrs[1].prefix = 128;
        n = 1;
    }
    if (n > MAX) n = MAX;
    list = (mg_gif *)mg_alloc(sizeof(mg_gif) * (size_t)(n + 1));
    /* The loopback first, as Linux lists it; then those that are up, but the host's own tunnels. */
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < n; i++) {
            mg_netif *f = &host[i];
            mg_gif *g;
            if ((pass == 0) != (f->kind == MG_IF_LOOPBACK)) continue;
            if (f->kind == MG_IF_LOOPBACK && kept) continue;
            if (f->kind != MG_IF_LOOPBACK && (f->kind == MG_IF_TUNNEL || !(f->flags & MG_IFF_UP))) continue;
            g = &list[kept++];
            g->host = *f;
            switch (f->kind) {
            case MG_IF_LOOPBACK: mg_strlcpy(g->name, "lo", sizeof(g->name)); break;
            case MG_IF_WIFI: snprintf(g->name, sizeof(g->name), "wlan%d", wlan++); break;
            case MG_IF_ETHERNET: snprintf(g->name, sizeof(g->name), "eth%d", eth++); break;
            case MG_IF_CELLULAR: snprintf(g->name, sizeof(g->name), "rmnet%d", rmnet++); break;
            default:
                if (f->flags & MG_IFF_POINTOPOINT) snprintf(g->name, sizeof(g->name), "ppp%d", ppp++);
                else snprintf(g->name, sizeof(g->name), "if%d", other++);
                break;
            }
        }
    }
    free(host);
    *out = list;
    return kept;
}

u32 mg_net_if_flags(const mg_gif *f)
{
    u32 flags = 0;
    if (f->host.flags & MG_IFF_UP) flags |= G_IFF_UP;
    if (f->host.flags & MG_IFF_RUNNING) flags |= G_IFF_RUNNING | G_IFF_LOWER_UP;
    if (f->host.kind == MG_IF_LOOPBACK) flags |= G_IFF_LOOPBACK;
    if (f->host.flags & MG_IFF_MULTICAST) flags |= G_IFF_MULTICAST;
    if (f->host.flags & MG_IFF_BROADCAST) flags |= G_IFF_BROADCAST;
    if (f->host.flags & MG_IFF_POINTOPOINT) flags |= G_IFF_POINTOPOINT | G_IFF_NOARP;
    return flags;
}

static void mask_of(int family, int prefix, u8 *out)
{
    int len = family == MG_AF_INET ? 4 : 16, i;
    memset(out, 0, 16);
    for (i = 0; i < len * 8 && i < prefix; i++) out[i / 8] |= (u8)(0x80 >> (i % 8));
}

/* The sockaddr_ll of an interface's link (AF_PACKET), as getifaddrs gives it on Linux. */
static u32 link_addr(const mg_gif *f, u8 *out)
{
    memset(out, 0, 20);
    mg_wr16(out, G_AF_PACKET);
    mg_wr32(out + 4, f->host.index);
    mg_wr16(out + 8, f->host.kind == MG_IF_LOOPBACK ? 772 : 1);   /* ARPHRD_LOOPBACK, ARPHRD_ETHER */
    if (f->host.kind == MG_IF_LOOPBACK) out[11] = 6;              /* (a loopback's is six zeros on Linux) */
    else if (f->host.hw_len > 0) {
        out[11] = (u8)f->host.hw_len;
        memcpy(out + 12, f->host.hw, (size_t)f->host.hw_len);
    }
    return 20;
}

/* One entry of getifaddrs's list, with its name and addresses in the same block (freeifaddrs frees each entry). */
typedef struct ifa_block {
    g_ifaddrs ifa;
    char name[16];
    u8 addr[G_SIN6_LEN], mask[G_SIN6_LEN], other[G_SIN6_LEN];
} ifa_block;

static int g_getifaddrs(g_ifaddrs **out)
{
    mg_gif *list = NULL;
    g_ifaddrs *head = NULL, **tail = &head;
    int n, i, k;
    if (!out) return -1;
    n = mg_net_interfaces_android(&list);
    if (n < 0) {
        mg_set_errno(GE_IO);
        return -1;
    }
    for (i = 0; i < n; i++) {
        /* The link of each first, as Linux's netlink answers list them, then every address of it. */
        ifa_block *b = (ifa_block *)mg_g_calloc(1, sizeof(ifa_block));
        mg_strlcpy(b->name, list[i].name, sizeof(b->name));
        b->ifa.ifa_name = b->name;
        b->ifa.ifa_flags = mg_net_if_flags(&list[i]);
        link_addr(&list[i], b->addr);
        b->ifa.ifa_addr = b->addr;
        *tail = &b->ifa;
        tail = &b->ifa.ifa_next;
    }
    for (i = 0; i < n; i++) {
        for (k = 0; k < list[i].host.naddrs; k++) {
            ifa_block *b = (ifa_block *)mg_g_calloc(1, sizeof(ifa_block));
            mg_sockaddr a = list[i].host.addrs[k].addr, m;
            bool v6 = a.family == MG_AF_INET6;
            mg_strlcpy(b->name, list[i].name, sizeof(b->name));
            b->ifa.ifa_name = b->name;
            b->ifa.ifa_flags = mg_net_if_flags(&list[i]);
            /* A link-local address names its interface, as Linux's do. */
            if (v6 && a.addr[0] == 0xFE && (a.addr[1] & 0xC0) == 0x80) a.scope_id = list[i].host.index;
            mg_net_sockaddr_out(&a, v6, b->addr);
            memset(&m, 0, sizeof(m));
            m.family = a.family;
            mask_of(a.family, list[i].host.addrs[k].prefix, m.addr);
            mg_net_sockaddr_out(&m, v6, b->mask);
            b->ifa.ifa_addr = b->addr;
            b->ifa.ifa_netmask = b->mask;
            /* An IPv4 address on a broadcast link has its broadcast address; an IPv6 one never (libcore takes it for an IPv4 one). */
            if (!v6 && (list[i].host.flags & MG_IFF_BROADCAST)) {
                mg_sockaddr bc = a;
                int j;
                for (j = 0; j < 4; j++) bc.addr[j] |= (u8)~m.addr[j];
                mg_net_sockaddr_out(&bc, false, b->other);
                b->ifa.ifa_ifu = b->other;
            }
            *tail = &b->ifa;
            tail = &b->ifa.ifa_next;
        }
    }
    free(list);
    *out = head;
    return 0;
}

static void g_freeifaddrs(g_ifaddrs *list)
{
    while (list) {
        g_ifaddrs *next = list->ifa_next;
        mg_g_free(list);
        list = next;
    }
}

static u32 g_if_nametoindex(const char *name)
{
    mg_gif *list = NULL;
    int n = mg_net_interfaces_android(&list), i;
    u32 index = 0;
    for (i = 0; name && i < n && !index; i++)
        if (!strcmp(list[i].name, name)) index = list[i].host.index;
    free(list);
    if (!index) mg_set_errno(GE_NODEV);
    return index;
}

static char *g_if_indextoname(u32 index, char *out)
{
    mg_gif *list = NULL;
    int n = mg_net_interfaces_android(&list), i;
    char *r = NULL;
    for (i = 0; i < n && !r; i++)
        if (list[i].host.index == index) r = (char *)memcpy(out, list[i].name, strlen(list[i].name) + 1);
    free(list);
    if (!r) mg_set_errno(GE_NXIO);
    return r;
}

static g_nameindex *g_if_nameindex(void)
{
    mg_gif *list = NULL;
    int n = mg_net_interfaces_android(&list), i;
    g_nameindex *v;
    if (n < 0) {
        mg_set_errno(GE_NOBUFS);
        return NULL;
    }
    v = (g_nameindex *)mg_g_calloc((size_t)n + 1, sizeof(g_nameindex));
    for (i = 0; i < n; i++) {
        v[i].if_index = list[i].host.index;
        v[i].if_name = mg_g_strdup(list[i].name);
    }
    free(list);
    return v;
}

static void g_if_freenameindex(g_nameindex *v)
{
    g_nameindex *p;
    for (p = v; p && p->if_name; p++) mg_g_free(p->if_name);
    mg_g_free(v);
}

/*
 * struct ifreq: the interface's name (16 bytes), then a union that is a
 * sockaddr, a short (flags) or an int (index, MTU) as the request has it.
 * Its largest member, struct ifmap, holds two unsigned longs, so the union
 * is 16 bytes in 32-bit Android and 24 in 64-bit.
 */
#define G_IFREQ (16u + (MG_GUEST_LP64 ? 24u : 16u))

static const mg_gif *if_named(const mg_gif *list, int n, const char *name)
{
    int i;
    for (i = 0; i < n; i++)
        if (!strncmp(list[i].name, name, 16)) return &list[i];
    return NULL;
}

static const mg_sockaddr *first_v4(const mg_gif *f)
{
    int k;
    for (k = 0; k < f->host.naddrs; k++)
        if (f->host.addrs[k].addr.family == MG_AF_INET) return &f->host.addrs[k].addr;
    return NULL;
}

int mg_net_if_ioctl(unsigned request, void *arg)
{
    u8 *rq = (u8 *)arg;
    mg_gif *list = NULL;
    const mg_gif *f;
    const mg_sockaddr *a;
    mg_sockaddr x;
    int n, e = 0, i, k;
    switch (request) {
    case 0x8912: case 0x8913: case 0x8915: case 0x8919: case 0x891b: case 0x8921: case 0x8927: case 0x8933: case 0x8910: break;
    case 0x8914: case 0x8916: case 0x891a: case 0x891c: case 0x8922: case 0x8924:
        /* SIOCSIF*: changing an interface is not an app's to do. */
        mg_set_errno(GE_PERM);
        return -1;
    default:
        return -2;
    }
    if (!rq) {
        mg_set_errno(GE_FAULT);
        return -1;
    }
    n = mg_net_interfaces_android(&list);
    if (n < 0) n = 0;
    if (request == 0x8912) {
        /* SIOCGIFCONF: a struct ifconf -- a length, then where the ifreqs go -- with an ifreq for each IPv4 address, as Linux has it. */
        int room = (int)mg_rd32(rq), used = 0;
        /* (The pointer after the length is aligned as a pointer is.) */
        u8 *buf = *(u8 **)(rq + sizeof(void *));
        for (i = 0; i < n; i++) {
            for (k = 0; k < list[i].host.naddrs; k++) {
                if (list[i].host.addrs[k].addr.family != MG_AF_INET) continue;
                if (buf) {
                    if (used + (int)G_IFREQ > room) break;
                    memset(buf + used, 0, G_IFREQ);
                    mg_strlcpy((char *)buf + used, list[i].name, 16);
                    mg_net_sockaddr_out(&list[i].host.addrs[k].addr, false, buf + used + 16);
                }
                used += (int)G_IFREQ;
            }
        }
        mg_wr32(rq, (u32)used);
        free(list);
        return 0;
    }
    if (request == 0x8910) {
        /* SIOCGIFNAME: the name of the index. */
        u32 index = mg_rd32(rq + 16);
        for (i = 0; i < n && list[i].host.index != index; i++) { }
        if (i < n) mg_strlcpy((char *)rq, list[i].name, 16);
        free(list);
        if (i < n) return 0;
        mg_set_errno(GE_NODEV);
        return -1;
    }
    f = if_named(list, n, (const char *)rq);
    if (!f) {
        free(list);
        mg_set_errno(GE_NODEV);
        return -1;
    }
    memset(rq + 16, 0, 16);
    switch (request) {
    case 0x8913: mg_wr16(rq + 16, (u16)mg_net_if_flags(f)); break;      /* SIOCGIFFLAGS */
    case 0x8921: mg_wr32(rq + 16, f->host.mtu); break;                  /* SIOCGIFMTU */
    case 0x8933: mg_wr32(rq + 16, f->host.index); break;                /* SIOCGIFINDEX */
    case 0x8927:                                                         /* SIOCGIFHWADDR: a sockaddr whose family is the hardware's type */
        mg_wr16(rq + 16, f->host.kind == MG_IF_LOOPBACK ? 772 : 1);
        if (f->host.kind != MG_IF_LOOPBACK && f->host.hw_len > 0) memcpy(rq + 18, f->host.hw, f->host.hw_len < 14 ? (size_t)f->host.hw_len : 14);
        break;
    default:                                                             /* SIOCGIFADDR, SIOCGIFBRDADDR, SIOCGIFNETMASK: of its first IPv4 address */
        a = first_v4(f);
        if (!a) {
            e = GE_ADDRNOTAVAIL;
            break;
        }
        x = *a;
        if (request != 0x8915) {
            int prefix = 0;
            for (k = 0; k < f->host.naddrs; k++)
                if (&f->host.addrs[k].addr == a) prefix = f->host.addrs[k].prefix;
            mask_of(MG_AF_INET, prefix, x.addr);
            if (request == 0x8919) {
                for (k = 0; k < 4; k++) x.addr[k] = (u8)(a->addr[k] | (u8)~x.addr[k]);
            }
        }
        mg_net_sockaddr_out(&x, false, rq + 16);
        break;
    }
    free(list);
    if (e) {
        mg_set_errno(e);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------- NETLINK_ROUTE
 *
 * What Linux's kernel answers on a socket of AF_NETLINK, NETLINK_ROUTE (the
 * socket is mg_net.c's): the list of links (RTM_GETLINK) and the list of
 * addresses (RTM_GETADDR). That is how a program lists the interfaces where
 * the C library gives it no getifaddrs -- Android's has one from API 24 on
 * only -- so Dart's dart:io (NetworkInterface.list of every Flutter app), Go's
 * net.Interfaces and Chromium's own getifaddrs all speak it themselves.
 * LocalSend, a Flutter app, could not learn its own address without it
 * ("SocketException: Failed listing interfaces").
 *
 * A message is Linux's, in the machine's byte order: a struct nlmsghdr (its
 * length, type, flags, sequence number and port, 16 bytes), the header of its
 * kind (struct ifinfomsg, struct ifaddrmsg, struct rtmsg), and attributes --
 * a length and a type of 16 bits each, the value, zeros up to four bytes. The
 * lists are the ones getifaddrs gives above.
 *
 * And the routes (RTM_GETROUTE), as far as the interfaces tell them: the route
 * to one address (`ip route get`) -- a local one by the loopback, one on an
 * interface's own network by that interface, any other by the default
 * interface, the one of the family's addresses that reach beyond their link,
 * else ENETUNREACH as Linux answers with no default route -- and the list, a
 * route for each interface's network and a default route of each family by
 * the default interface. No gateway is told: the host's routing table is not
 * read. Gecko's NetlinkService takes the link to be up only when the route to
 * 8.8.8.8 or 2001:4860:4860::8888 is answered, and Firefox, told EOPNOTSUPP,
 * was offline: no site opened (report #155).
 *
 * Nothing else is answered: one link asked for by its index and the
 * neighbours, which Android would tell, are EOPNOTSUPP (the log says so once),
 * and what would change anything is EPERM, as an app is told on Android.
 */

#define G_NLMSG_ERROR 2
#define G_NLMSG_DONE 3
#define G_NLM_F_REQUEST 1
#define G_NLM_F_MULTI 2
#define G_NLM_F_ACK 4
#define G_NLM_F_DUMP 0x300             /* NLM_F_ROOT | NLM_F_MATCH: the kernel takes either of them for "the whole list" */
#define G_RTM_BASE 16
#define G_RTM_NEWLINK 16
#define G_RTM_GETLINK 18
#define G_RTM_NEWADDR 20
#define G_RTM_GETADDR 22
#define G_RTM_NEWROUTE 24
#define G_RTM_GETROUTE 26
#define G_RTA_DST 1
#define G_RTA_OIF 4
#define G_RTA_PRIORITY 6
#define G_RTA_PREFSRC 7
#define G_RTA_TABLE 15
#define G_RT_TABLE_MAIN 254
#define G_RT_TABLE_LOCAL 255
#define G_RTN_UNICAST 1
#define G_RTN_LOCAL 2
#define G_RTPROT_KERNEL 2
#define G_RTPROT_BOOT 3
#define G_RT_SCOPE_UNIVERSE 0
#define G_RT_SCOPE_LINK 253
#define G_RT_SCOPE_HOST 254
#define G_RTM_F_CLONED 0x200
#define G_IFLA_ADDRESS 1
#define G_IFLA_BROADCAST 2
#define G_IFLA_IFNAME 3
#define G_IFLA_MTU 4
#define G_IFLA_OPERSTATE 16
#define G_IFA_ADDRESS 1
#define G_IFA_LOCAL 2
#define G_IFA_LABEL 3
#define G_IFA_BROADCAST 4
#define G_IFA_CACHEINFO 6
#define G_IFA_FLAGS 8
#define G_IFA_F_PERMANENT 0x80

/*
 * A datagram of the answer holds as many messages as fit, as Linux's do. (Linux fills up to a page; a reader whose buffer is
 * smaller loses the rest of the datagram, and Dart's is 2048 bytes.) A message of a list is no longer than NL_MESSAGE.
 */
enum { NL_DATAGRAM = 2048, NL_MESSAGE = 128 };

typedef struct nl_out {
    void (*put)(void *to, const u8 *msg, u32 len);
    void *to;
    u32 n;
    u8 buf[NL_DATAGRAM];
} nl_out;

static void nl_flush(nl_out *o)
{
    if (o->n) o->put(o->to, o->buf, o->n);
    o->n = 0;
}

/* One more message of the datagram being filled, which goes out first when it has no room for it. */
static void nl_add(nl_out *o, const u8 *m, u32 len)
{
    if (o->n + len > sizeof(o->buf)) nl_flush(o);
    memcpy(o->buf + o->n, m, len);
    o->n += len;
}

static void nl_head(u8 *m, u32 len, u16 type, u16 flags, u32 seq, u32 pid)
{
    mg_wr32(m, len);
    mg_wr16(m + 4, type);
    mg_wr16(m + 6, flags);
    mg_wr32(m + 8, seq);
    mg_wr32(m + 12, pid);
}

/* An attribute at the message's end, *n: its length and type, the value, and zeros up to four bytes. */
static void nl_attr(u8 *m, u32 *n, u16 type, const void *value, u32 len)
{
    u8 *p = m + *n;
    u32 padded = (len + 3) & ~3u;
    memset(p, 0, 4 + padded);
    mg_wr16(p, (u16)(4 + len));
    mg_wr16(p + 2, type);
    memcpy(p + 4, value, len);
    *n += 4 + padded;
}

static void nl_attr32(u8 *m, u32 *n, u16 type, u32 value)
{
    u8 v[4];
    mg_wr32(v, value);
    nl_attr(m, n, type, v, 4);
}

/* RTM_NEWLINK: an interface. Its length. */
static u32 nl_link(u8 *m, const mg_gif *f, u32 seq, u32 pid)
{
    u8 ll[20], all[8];
    /* IF_OPER_UNKNOWN is what Linux says of its loopback; the others are IF_OPER_UP or IF_OPER_DOWN. */
    u8 state = (u8)(f->host.kind == MG_IF_LOOPBACK ? 0 : (f->host.flags & MG_IFF_RUNNING) ? 6 : 2);
    u32 n = 32, hw;
    link_addr(f, ll);
    hw = ll[11] < 8 ? ll[11] : 8;
    /* struct ifinfomsg: the family (none), the hardware's type, the index, the flags, and which of them changed (none). */
    memset(m + 16, 0, 16);
    mg_wr16(m + 18, mg_rd16(ll + 8));
    mg_wr32(m + 20, f->host.index);
    mg_wr32(m + 24, mg_net_if_flags(f));
    nl_attr(m, &n, G_IFLA_IFNAME, f->name, (u32)strlen(f->name) + 1);
    nl_attr(m, &n, G_IFLA_OPERSTATE, &state, 1);
    nl_attr32(m, &n, G_IFLA_MTU, f->host.mtu);
    if (hw) {
        /* The hardware's address, and the one that reaches every station of the link (a loopback's are zeros). */
        nl_attr(m, &n, G_IFLA_ADDRESS, ll + 12, hw);
        memset(all, f->host.kind == MG_IF_LOOPBACK ? 0 : 0xFF, sizeof(all));
        nl_attr(m, &n, G_IFLA_BROADCAST, all, hw);
    }
    nl_head(m, n, G_RTM_NEWLINK, G_NLM_F_MULTI, seq, pid);
    return n;
}

/* RTM_NEWADDR: the address `k` of an interface. Its length. */
static u32 nl_addr(u8 *m, const mg_gif *f, int k, u32 seq, u32 pid)
{
    const u8 *a = f->host.addrs[k].addr.addr;
    bool v6 = f->host.addrs[k].addr.family == MG_AF_INET6;
    int prefix = f->host.addrs[k].prefix, j;
    u8 cache[16], scope;
    u32 n = 24;
    /* RT_SCOPE_HOST for the machine's own address, RT_SCOPE_LINK for a link-local one, RT_SCOPE_UNIVERSE for the rest. */
    if (v6) scope = (u8)(is_loopback_v6(a) ? 254 : (a[0] == 0xFE && (a[1] & 0xC0) == 0x80) ? 253 : 0);
    else scope = (u8)(a[0] == 127 ? 254 : (a[0] == 169 && a[1] == 254) ? 253 : 0);
    /* struct ifaddrmsg: the family, the prefix's length, the flags (permanent: no lifetime is known here), the scope, the interface's index. */
    m[16] = (u8)(v6 ? G_AF_INET6 : G_AF_INET);
    m[17] = (u8)prefix;
    m[18] = G_IFA_F_PERMANENT;
    m[19] = scope;
    mg_wr32(m + 20, f->host.index);
    nl_attr(m, &n, G_IFA_ADDRESS, a, v6 ? 16 : 4);
    if (!v6) {
        /* IPv4's: the address once more as the local one (IFA_ADDRESS is the far end's on a point-to-point link), the broadcast address, the interface's name. */
        nl_attr(m, &n, G_IFA_LOCAL, a, 4);
        if (f->host.flags & MG_IFF_BROADCAST) {
            u8 mask[16], bc[4];
            mask_of(MG_AF_INET, prefix, mask);
            for (j = 0; j < 4; j++) bc[j] = (u8)(a[j] | (u8)~mask[j]);
            nl_attr(m, &n, G_IFA_BROADCAST, bc, 4);
        }
        nl_attr(m, &n, G_IFA_LABEL, f->name, (u32)strlen(f->name) + 1);
    }
    nl_attr32(m, &n, G_IFA_FLAGS, G_IFA_F_PERMANENT);
    /* struct ifa_cacheinfo: preferred and valid for ever; when it was made and last changed is not known. */
    memset(cache, 0, sizeof(cache));
    mg_wr32(cache, 0xFFFFFFFFu);
    mg_wr32(cache + 4, 0xFFFFFFFFu);
    nl_attr(m, &n, G_IFA_CACHEINFO, cache, sizeof(cache));
    nl_head(m, n, G_RTM_NEWADDR, G_NLM_F_MULTI, seq, pid);
    return n;
}

/* ------------------------------------------------------------ the routes */

/* Whether an address reaches beyond its own link: not the loopback's, not link-local, not unspecified; of IPv6 a global one (2000::/3). */
static bool beyond_link(const u8 *a, bool v6)
{
    if (!v6) return a[0] != 127 && a[0] != 0 && !(a[0] == 169 && a[1] == 254);
    return (a[0] & 0xE0) == 0x20;
}

/* Whether `a` is on the network of address `k` of an interface (its first `prefix` bits). */
static bool on_network(const u8 *a, const mg_gif *f, int k)
{
    u8 mask[16];
    int j, len = f->host.addrs[k].addr.family == MG_AF_INET6 ? 16 : 4;
    mask_of(f->host.addrs[k].addr.family, f->host.addrs[k].prefix, mask);
    for (j = 0; j < len; j++)
        if ((a[j] & mask[j]) != (f->host.addrs[k].addr.addr[j] & mask[j])) return false;
    return true;
}

/* An interface that carries the family's traffic beyond the link: up and running, not the loopback, with such an address (its index there, else -1). */
static int usable_addr(const mg_gif *f, bool v6)
{
    int k;
    if (f->host.kind == MG_IF_LOOPBACK || (f->host.flags & (MG_IFF_UP | MG_IFF_RUNNING)) != (MG_IFF_UP | MG_IFF_RUNNING)) return -1;
    for (k = 0; k < f->host.naddrs; k++)
        if (f->host.addrs[k].addr.family == (v6 ? MG_AF_INET6 : MG_AF_INET) && beyond_link(f->host.addrs[k].addr.addr, v6)) return k;
    return -1;
}

/* The default interface of the family, as Windows' metrics would mostly choose it: Ethernet, then Wi-Fi, then the cellular network, then any other. -1: none. */
static int default_interface(const mg_gif *list, int count, bool v6, int *addr)
{
    static const int order[] = { MG_IF_ETHERNET, MG_IF_WIFI, MG_IF_CELLULAR, -1 };
    int o, i, k;
    for (o = 0; o < (int)MG_COUNT(order); o++) {
        for (i = 0; i < count; i++) {
            if (order[o] >= 0 ? list[i].host.kind != order[o] : (list[i].host.kind == MG_IF_ETHERNET || list[i].host.kind == MG_IF_WIFI || list[i].host.kind == MG_IF_CELLULAR)) continue;
            if ((k = usable_addr(&list[i], v6)) >= 0) {
                *addr = k;
                return i;
            }
        }
    }
    return -1;
}

/*
 * RTM_NEWROUTE: a route to dst/dst_len by the interface of index `oif`, from `src` (NULL: none said). Its length. A route
 * asked for alone is said as Linux's rt_fill_info says it (a clone of the table's, its protocol unknown).
 */
static u32 nl_route(u8 *m, bool v6, const u8 *dst, int dst_len, u8 table, u8 type, u8 scope, u8 protocol, bool asked, u32 oif, const u8 *src, u16 flags,
                    u32 seq, u32 pid)
{
    u32 n = 28, len = v6 ? 16 : 4;
    memset(m + 16, 0, 12);
    m[16] = (u8)(v6 ? G_AF_INET6 : G_AF_INET);
    m[17] = (u8)dst_len;
    m[20] = table;
    m[21] = asked ? 0 : protocol;
    m[22] = scope;
    m[23] = type;
    mg_wr32(m + 24, asked ? G_RTM_F_CLONED : 0);
    nl_attr32(m, &n, G_RTA_TABLE, table);
    if (dst_len) nl_attr(m, &n, G_RTA_DST, dst, len);
    nl_attr32(m, &n, G_RTA_OIF, oif);
    if (src) nl_attr(m, &n, G_RTA_PREFSRC, src, len);
    if (!asked && type == G_RTN_UNICAST) nl_attr32(m, &n, G_RTA_PRIORITY, v6 ? 256 : 0);
    nl_head(m, n, G_RTM_NEWROUTE, flags, seq, pid);
    return n;
}

/* The route to `dst` (RTM_GETROUTE without NLM_F_DUMP): its message's length, or 0 with *e the errno when there is none. */
static u32 route_to(u8 *m, const mg_gif *list, int count, bool v6, const u8 *dst, u32 seq, u32 pid, int *e)
{
    int i, k, len = v6 ? 16 : 4, lo = -1;
    for (i = 0; i < count; i++)
        if (list[i].host.kind == MG_IF_LOOPBACK) lo = i;
    /* An address of the machine's own, the loopback's among them: by the loopback, from itself (table local). */
    if (v6 ? is_loopback_v6(dst) : dst[0] == 127) {
        if (lo >= 0) return nl_route(m, v6, dst, len * 8, G_RT_TABLE_LOCAL, G_RTN_LOCAL, G_RT_SCOPE_HOST, G_RTPROT_KERNEL, true, list[lo].host.index, dst, 0, seq, pid);
    }
    for (i = 0; i < count; i++)
        for (k = 0; k < list[i].host.naddrs; k++)
            if (list[i].host.addrs[k].addr.family == (v6 ? MG_AF_INET6 : MG_AF_INET) && !memcmp(list[i].host.addrs[k].addr.addr, dst, (size_t)len))
                return nl_route(m, v6, dst, len * 8, G_RT_TABLE_LOCAL, G_RTN_LOCAL, G_RT_SCOPE_HOST, G_RTPROT_KERNEL, true,
                                list[lo >= 0 ? lo : i].host.index, dst, 0, seq, pid);
    /* On an interface's own network: by it, from its address there. */
    for (i = 0; i < count; i++) {
        if (list[i].host.kind == MG_IF_LOOPBACK || !(list[i].host.flags & MG_IFF_RUNNING)) continue;
        for (k = 0; k < list[i].host.naddrs; k++)
            if (list[i].host.addrs[k].addr.family == (v6 ? MG_AF_INET6 : MG_AF_INET) && list[i].host.addrs[k].prefix > 0 && on_network(dst, &list[i], k))
                return nl_route(m, v6, dst, len * 8, G_RT_TABLE_MAIN, G_RTN_UNICAST, G_RT_SCOPE_UNIVERSE, G_RTPROT_KERNEL, true, list[i].host.index,
                                list[i].host.addrs[k].addr.addr, 0, seq, pid);
    }
    /* Anywhere else: by the default interface. */
    i = default_interface(list, count, v6, &k);
    if (i < 0) {
        *e = GE_NETUNREACH;
        return 0;
    }
    return nl_route(m, v6, dst, len * 8, G_RT_TABLE_MAIN, G_RTN_UNICAST, G_RT_SCOPE_UNIVERSE, G_RTPROT_BOOT, true, list[i].host.index,
                    list[i].host.addrs[k].addr.addr, 0, seq, pid);
}

/* The list of routes of a family: each interface's networks (each once), then the default route by the default interface. How many. */
static int route_list(nl_out *o, u8 *m, const mg_gif *list, int count, bool v6, u32 seq, u32 pid)
{
    int i, k, j, sent = 0, len = v6 ? 16 : 4;
    for (i = 0; i < count; i++) {
        if (list[i].host.kind == MG_IF_LOOPBACK || !(list[i].host.flags & MG_IFF_RUNNING)) continue;
        for (k = 0; k < list[i].host.naddrs; k++) {
            u8 net[16], mask[16];
            bool seen = false;
            if (list[i].host.addrs[k].addr.family != (v6 ? MG_AF_INET6 : MG_AF_INET) || list[i].host.addrs[k].prefix <= 0) continue;
            for (j = 0; j < k && !seen; j++)
                seen = list[i].host.addrs[j].addr.family == list[i].host.addrs[k].addr.family && list[i].host.addrs[j].prefix == list[i].host.addrs[k].prefix
                       && on_network(list[i].host.addrs[j].addr.addr, &list[i], k);
            if (seen) continue;
            mask_of(list[i].host.addrs[k].addr.family, list[i].host.addrs[k].prefix, mask);
            for (j = 0; j < len; j++) net[j] = (u8)(list[i].host.addrs[k].addr.addr[j] & mask[j]);
            nl_add(o, m, nl_route(m, v6, net, list[i].host.addrs[k].prefix, G_RT_TABLE_MAIN, G_RTN_UNICAST, G_RT_SCOPE_LINK, G_RTPROT_KERNEL, false,
                                  list[i].host.index, v6 ? NULL : list[i].host.addrs[k].addr.addr, G_NLM_F_MULTI, seq, pid));
            sent++;
        }
    }
    i = default_interface(list, count, v6, &k);
    if (i >= 0) {
        static const u8 any[16];
        nl_add(o, m, nl_route(m, v6, any, 0, G_RT_TABLE_MAIN, G_RTN_UNICAST, G_RT_SCOPE_UNIVERSE, G_RTPROT_BOOT, false, list[i].host.index, NULL, G_NLM_F_MULTI,
                              seq, pid));
        sent++;
    }
    return sent;
}

/* The value of attribute `type` of a request whose attributes begin at `from`, `want` bytes of it: NULL when it has none so long. */
static const u8 *request_attr(const u8 *h, u32 len, u32 from, u16 type, u32 want)
{
    u32 at = from;
    while (at + 4 <= len) {
        u32 n = mg_rd16(h + at);
        if (n < 4 || at + n > len) break;
        if (mg_rd16(h + at + 2) == type) return n - 4 >= want ? h + at + 4 : NULL;
        at += (n + 3) & ~3u;
    }
    return NULL;
}

/* NLMSG_ERROR, a datagram of its own: the errno, negative (0: an acknowledgement), and the request -- whole with an error, its header alone with none. */
static void nl_error(nl_out *o, const u8 *h, u32 len, int e, u32 seq, u32 pid)
{
    u32 echoed = e ? len : 16, total = 20 + echoed, padded = (total + 3) & ~3u;
    u8 *m = (u8 *)mg_alloc(padded);
    nl_head(m, total, G_NLMSG_ERROR, 0, seq, pid);
    mg_wr32(m + 16, (u32)-e);
    memcpy(m + 20, h, echoed);
    nl_flush(o);
    o->put(o->to, m, padded);
    free(m);
}

void mg_net_rtnetlink(const u8 *req, u32 n, u32 pid, void (*put)(void *to, const u8 *msg, u32 len), void *to)
{
    nl_out o;
    mg_gif *list = NULL;
    int count = -1, i, k, v6;          /* (the interfaces are asked for once, when the first list is wanted) */
    u8 m[NL_MESSAGE];
    u32 at = 0;
    o.put = put;
    o.to = to;
    o.n = 0;
    while (at + 16 <= n) {
        const u8 *h = req + at;
        u32 len = mg_rd32(h), seq = mg_rd32(h + 8);
        u16 type = mg_rd16(h + 4), flags = mg_rd16(h + 6);
        int e = 0, sent = 0;
        bool listed = false;
        if (len < 16 || len > n - at) break;
        /* (What is no request, a control message, and a request too short to say its family are passed over, as the kernel passes them.) */
        if ((flags & G_NLM_F_REQUEST) && type >= G_RTM_BASE && len > 16) {
            int family = h[16];
            if (((type - G_RTM_BASE) & 3) != 2) {
                /* RTM_NEW*, RTM_DEL*, RTM_SET*: not an app's to do. */
                e = GE_PERM;
            } else if ((type == G_RTM_GETLINK || type == G_RTM_GETADDR) && (flags & G_NLM_F_DUMP)) {
                if (count < 0) {
                    count = mg_net_interfaces_android(&list);
                    if (count < 0) count = 0;
                }
                if (type == G_RTM_GETLINK) {
                    for (i = 0; i < count; i++, sent++) nl_add(&o, m, nl_link(m, &list[i], seq, pid));
                } else {
                    /* IPv4's of every interface, then IPv6's in datagrams of their own, as the kernel goes through its families; one family alone when the request names it. */
                    for (v6 = 0; v6 < 2; v6++) {
                        if (family == (v6 ? G_AF_INET : G_AF_INET6)) continue;
                        for (i = 0; i < count; i++) {
                            for (k = 0; k < list[i].host.naddrs; k++) {
                                if (list[i].host.addrs[k].addr.family != (v6 ? MG_AF_INET6 : MG_AF_INET)) continue;
                                nl_add(&o, m, nl_addr(m, &list[i], k, seq, pid));
                                sent++;
                            }
                        }
                        nl_flush(&o);
                    }
                }
                /* NLMSG_DONE ends the list, in a datagram of its own: the list's outcome, 0. */
                nl_flush(&o);
                nl_head(m, 20, G_NLMSG_DONE, G_NLM_F_MULTI, seq, pid);
                mg_wr32(m + 16, 0);
                nl_add(&o, m, 20);
                nl_flush(&o);
                listed = true;
                if (mg_net_trace_wanted())
                    mg_net_trace("netlink: %s listed (family %d asked): %d messages", type == G_RTM_GETLINK ? "the links" : "the addresses", family, sent);
            } else if (type == G_RTM_GETROUTE) {
                if (count < 0) {
                    count = mg_net_interfaces_android(&list);
                    if (count < 0) count = 0;
                }
                if (flags & G_NLM_F_DUMP) {
                    /* The list: IPv4's routes, then IPv6's in datagrams of their own; one family alone when the request names it (else, AF_UNSPEC or
                       Gecko's AF_PACKET, every family, as the kernel falls back to PF_UNSPEC's dump). Then NLMSG_DONE. */
                    for (v6 = 0; v6 < 2; v6++) {
                        if (family == (v6 ? G_AF_INET : G_AF_INET6)) continue;
                        sent += route_list(&o, m, list, count, v6 != 0, seq, pid);
                        nl_flush(&o);
                    }
                    nl_head(m, 20, G_NLMSG_DONE, G_NLM_F_MULTI, seq, pid);
                    mg_wr32(m + 16, 0);
                    nl_add(&o, m, 20);
                    nl_flush(&o);
                    listed = true;
                    if (mg_net_trace_wanted()) mg_net_trace("netlink: the routes listed (family %d asked): %d messages", family, sent);
                } else if (family != G_AF_INET && family != G_AF_INET6) {
                    e = GE_AFNOSUPPORT;
                } else {
                    /* One route, to the request's RTA_DST (none: to anywhere, the unspecified address), in a datagram of its own. */
                    static const u8 none[16];
                    u32 alen = family == G_AF_INET6 ? 16 : 4, rn;
                    const u8 *dst = len >= 28 ? request_attr(h, len, 28, G_RTA_DST, alen) : NULL;
                    rn = route_to(m, list, count, family == G_AF_INET6, dst ? dst : none, seq, pid, &e);
                    if (rn) {
                        nl_add(&o, m, rn);
                        nl_flush(&o);
                    }
                    if (mg_net_trace_wanted())
                        mg_net_trace("netlink: the route to an address of family %d asked: %s", family, rn ? "by an interface" : "none (ENETUNREACH)");
                }
            } else {
                e = GE_OPNOTSUPP;
                mg_note_once("network: NETLINK_ROUTE was asked what is not answered here (message type %u, flags 0x%x); the app is told EOPNOTSUPP", (unsigned)type,
                             (unsigned)flags);
            }
        }
        if (e || (!listed && (flags & G_NLM_F_ACK))) nl_error(&o, h, len, e, seq, pid);
        at += (len + 3) & ~3u;
    }
    nl_flush(&o);
    free(list);
}

/* -------------------------------------------------------------- resolving */

/* What needs no network: "localhost" and its kin, as Android's /system/etc/hosts has them. 0: not one of them; else how many addresses. */
static int known_name(const char *name, int family, mg_sockaddr out[2])
{
    bool v4 = !strcmp(name, "localhost") || !strcmp(name, "localhost.localdomain");
    bool v6 = !strcmp(name, "ip6-localhost") || !strcmp(name, "ip6-loopback");
    memset(out, 0, sizeof(mg_sockaddr) * 2);
    if (!v4 && !v6) return 0;
    if (v4 && family != G_AF_INET6) {
        out[0].family = MG_AF_INET;
        out[0].addr[0] = 127;
        out[0].addr[3] = 1;
        return 1;
    }
    /* (localhost asked for as IPv6 alone is ::1, which Android's file does not say; no app is better served by a failure there.) */
    if (family != G_AF_INET) {
        out[0].family = MG_AF_INET6;
        out[0].addr[15] = 1;
        return 1;
    }
    return -1;
}

/* A number as an address, with a scope after "%" for IPv6 (an index or an interface's name). */
static bool numeric_host(const char *s, mg_sockaddr *a)
{
    char text[64];
    const char *scope = strchr(s, '%');
    u32 v4;
    memset(a, 0, sizeof(*a));
    if (strlen(s) >= sizeof(text)) return false;
    mg_strlcpy(text, s, sizeof(text));
    if (scope) text[scope - s] = 0;
    if (parse_v6(text, a->addr)) {
        a->family = MG_AF_INET6;
        if (scope) {
            char *end;
            unsigned long index = strtoul(scope + 1, &end, 10);
            if (*end || end == scope + 1) {
                index = g_if_nametoindex(scope + 1);
                if (!index) return false;
            }
            a->scope_id = (u32)index;
        }
        return true;
    }
    if (!scope && g_inet_aton(text, &v4)) {
        a->family = MG_AF_INET;
        memcpy(a->addr, &v4, 4);
        return true;
    }
    return false;
}

static int eai_of(int host_eai)
{
    switch (host_eai) {
    case MG_EAI_OK: return 0;
    case MG_EAI_NONAME: return G_EAI_NODATA;
    case MG_EAI_AGAIN: return G_EAI_AGAIN;
    case MG_EAI_NODATA: return G_EAI_NODATA;
    case MG_EAI_FAMILY: return G_EAI_FAMILY;
    case MG_EAI_MEMORY: return G_EAI_MEMORY;
    case MG_EAI_SYSTEM:
        mg_set_errno(GE_IO);
        return G_EAI_SYSTEM;
    default: return G_EAI_FAIL;
    }
}

static const char *eai_text(int code)
{
    static const char *const text[] = {
        "Success", "Address family for hostname not supported", "Temporary failure in name resolution", "Invalid value for ai_flags",
        "Non-recoverable failure in name resolution", "ai_family not supported", "Memory allocation failure", "No address associated with hostname",
        "Name or service not known", "Servname not supported for ai_socktype", "ai_socktype not supported", "System error",
        "Invalid value for hints", "Resolved protocol is unknown", "Argument buffer overflow",
    };
    return code >= 0 && code < (int)MG_COUNT(text) ? text[code] : "Unknown error";
}

/* The first name an app has the host's resolver look up (numbers and "localhost" are not): the name, which is the app's server's, and how many addresses; not the addresses. */
static void said_first_name(const char *name, int e, int count)
{
    static volatile i32 said;
    if (said || mg_atomic_xchg(&said, 1)) return;
    if (e) mg_info("network: the first name the app asked the resolver for, \"%.100s\", was not found: %s", name, eai_text(e));
    else mg_info("network: the first name the app asked the resolver for, \"%.100s\", has %d address%s", name, count, count == 1 ? "" : "es");
}

/*
 * A name of Google's location server (VoilaTileService, which Google Play services' network location asks where the Wi-Fi
 * networks a scan heard are -- GmsCore's GmsCoreVoilaTileGrpc): whether the app's Google Play services looked it up at all,
 * the first time it was found, and each time it was not (four lines at most), so that a phone's log tells a network location
 * that never asked the server from one that asked and had no fix all the same (what the server answered is inside TLS).
 */
static void said_location_server(const char *name, int e, int count)
{
    static volatile i32 found, failed;
    if (strcmp(name, "voilatile-pa.googleapis.com") && strcmp(name, "voilatile-pa.mtls.googleapis.com")) return;
    if (!e) {
        if (!found && !mg_atomic_xchg(&found, 1))
            mg_info("network: Google's location server, \"%.100s\" (Google Play services' network location asks it where Wi-Fi networks are), has %d address%s",
                    name, count, count == 1 ? "" : "es");
    } else if (mg_atomic_add(&failed, 1) <= 3) {
        mg_info("network: Google's location server, \"%.100s\", was not found: %s", name, eai_text(e));
    }
}

/*
 * The addresses of a name for getaddrinfo and gethostbyname: a number, one of
 * the names Android knows without asking, or the host's resolver's answer.
 * `numeric_only`: AI_NUMERICHOST. 0 and a malloc'd array, or an EAI_* code.
 */
static int addresses_of(const char *node, int family, bool numeric_only, bool addrconfig, bool want_canon, mg_sockaddr **out, int *count, char **canon)
{
    mg_sockaddr known[2];
    int n, e;
    *out = NULL;
    *count = 0;
    if (canon) *canon = NULL;
    if (numeric_host(node, &known[0])) {
        if ((family == G_AF_INET && known[0].family != MG_AF_INET) || (family == G_AF_INET6 && known[0].family != MG_AF_INET6)) return G_EAI_NONAME;
        n = 1;
    } else if (numeric_only) {
        return G_EAI_NONAME;
    } else if ((n = known_name(node, family, known)) != 0) {
        if (n < 0) return G_EAI_NODATA;
    } else {
        int hf = family == G_AF_INET ? MG_AF_INET : family == G_AF_INET6 ? MG_AF_INET6 : 0, host_e;
        mg_sockaddr *found = NULL;
        u64 began = mg_time_monotonic_ns();
        host_e = mg_net_resolve(node, hf, (want_canon ? MG_RESOLVE_CANONICAL : 0) | (addrconfig ? MG_RESOLVE_ADDRCONFIG : 0), &found, &n, canon);
        e = eai_of(host_e);
        /* What the host's resolver was asked and how soon it answered: a name found at one time and not at another (on a
           phone with a VPN, Facebook's) is told apart by these. */
        mg_net_trace("the resolver on %s (%s%s): %s%s after %u ms", node, hf == MG_AF_INET ? "IPv4" : hf == MG_AF_INET6 ? "IPv6" : "any family",
                     addrconfig ? ", AI_ADDRCONFIG" : "", host_e == MG_EAI_OK ? "found" : host_e == MG_EAI_NONAME ? "no such name" : host_e == MG_EAI_NODATA ? "no addresses" : "failed",
                     host_e == MG_EAI_OK || host_e == MG_EAI_NONAME || host_e == MG_EAI_NODATA ? "" : " (an error of its own)",
                     (unsigned)((mg_time_monotonic_ns() - began) / 1000000u));
        said_first_name(node, e, n);
        said_location_server(node, e, n);
        if (e) return e;
        *out = found;
        *count = n;
        return 0;
    }
    *out = (mg_sockaddr *)mg_alloc(sizeof(mg_sockaddr) * (size_t)n);
    memcpy(*out, known, sizeof(mg_sockaddr) * (size_t)n);
    *count = n;
    if (canon && want_canon) *canon = mg_strdup(node);
    return 0;
}

static g_addrinfo *new_entry(const mg_sockaddr *a, int flags, int socktype, int protocol, const char *canon)
{
    size_t name_len = canon ? strlen(canon) + 1 : 0;
    g_addrinfo *ai = (g_addrinfo *)mg_g_calloc(1, sizeof(g_addrinfo) + G_SIN6_LEN + name_len);
    u8 *addr = (u8 *)(ai + 1);
    ai->ai_flags = flags;
    ai->ai_family = a->family == MG_AF_INET6 ? G_AF_INET6 : G_AF_INET;
    ai->ai_socktype = socktype;
    ai->ai_protocol = protocol;
    ai->ai_addrlen = mg_net_sockaddr_out(a, a->family == MG_AF_INET6, addr);
    ai->ai_addr = addr;
    if (canon) {
        ai->ai_canonname = (char *)addr + G_SIN6_LEN;
        memcpy(ai->ai_canonname, canon, name_len);
    }
    return ai;
}

static void g_freeaddrinfo(g_addrinfo *ai)
{
    while (ai) {
        g_addrinfo *next = ai->ai_next;
        mg_g_free(ai);
        ai = next;
    }
}

static int g_getaddrinfo(const char *node, const char *service, const g_addrinfo *hints, g_addrinfo **res)
{
    static const int types[] = { G_SOCK_DGRAM, G_SOCK_STREAM };
    int flags = 0, family = G_AF_UNSPEC, socktype = 0, protocol = 0, port = 0, count = 0, e, t, i;
    mg_sockaddr *addrs = NULL;
    char *canon = NULL;
    g_addrinfo *head = NULL, **tail = &head;
    if (!res) return G_EAI_FAIL;
    *res = NULL;
    if (hints) {
        if (hints->ai_addrlen || hints->ai_canonname || hints->ai_addr || hints->ai_next) return G_EAI_BADHINTS;
        flags = hints->ai_flags;
        family = hints->ai_family;
        socktype = hints->ai_socktype;
        protocol = hints->ai_protocol;
        if (flags & ~G_AI_MASK) return G_EAI_BADFLAGS;
        if (family != G_AF_UNSPEC && family != G_AF_INET && family != G_AF_INET6) return G_EAI_FAMILY;
        if (socktype && socktype != G_SOCK_STREAM && socktype != G_SOCK_DGRAM && socktype != G_SOCK_RAW) return G_EAI_SOCKTYPE;
        if ((socktype == G_SOCK_STREAM && protocol && protocol != 6) || (socktype == G_SOCK_DGRAM && protocol && protocol != 17)) return G_EAI_BADHINTS;
    }
    if ((!node || !*node) && (!service || !*service)) return G_EAI_NONAME;
    if ((flags & G_AI_CANONNAME) && !node) return G_EAI_BADFLAGS;
    if (service && *service) {
        char *end;
        unsigned long v = strtoul(service, &end, 10);
        if (socktype == G_SOCK_RAW) return G_EAI_SERVICE;
        if (!*end && end != service) {
            if (v > 65535) return G_EAI_SERVICE;
            port = (int)v;
        } else {
            if (flags & G_AI_NUMERICSERV) return G_EAI_NONAME;
            if ((port = service_port(service, socktype)) < 0) return G_EAI_SERVICE;
        }
    }
    if (!node || !*node) {
        /* No name: the wildcard address to bind to (AI_PASSIVE), or the loopback to connect to; IPv6 first, as bionic lists them. */
        addrs = (mg_sockaddr *)mg_alloc(sizeof(mg_sockaddr) * 2);
        if (family != G_AF_INET) {
            addrs[count].family = MG_AF_INET6;
            if (!(flags & G_AI_PASSIVE)) addrs[count].addr[15] = 1;
            count++;
        }
        if (family != G_AF_INET6) {
            addrs[count].family = MG_AF_INET;
            if (!(flags & G_AI_PASSIVE)) {
                addrs[count].addr[0] = 127;
                addrs[count].addr[3] = 1;
            }
            count++;
        }
    } else if ((e = addresses_of(node, family, (flags & G_AI_NUMERICHOST) != 0, (flags & G_AI_ADDRCONFIG) != 0, (flags & G_AI_CANONNAME) != 0, &addrs, &count, &canon)) != 0) {
        mg_net_trace("the name %s: not found (getaddrinfo error %d)", node, e);
        return e;
    }
    if (node && *node && mg_net_trace_wanted()) {
        char first[64] = "";
        if (count) g_inet_ntop(addrs[0].family == MG_AF_INET6 ? G_AF_INET6 : G_AF_INET, addrs[0].addr, first, sizeof(first));
        mg_net_trace("the name %s: %d addresses, the first %s", node, count, first);
    }
    /* With no type asked for, every address once as a datagram one and once as a stream one, in that order, as bionic gives them. */
    for (t = 0; t < (socktype ? 1 : 2); t++) {
        int type = socktype ? socktype : types[t];
        for (i = 0; i < count; i++) {
            mg_sockaddr a = addrs[i];
            g_addrinfo *ai;
            a.port = (u16)port;
            ai = new_entry(&a, flags, type, type == G_SOCK_STREAM ? 6 : type == G_SOCK_DGRAM ? 17 : protocol, head ? NULL : (flags & G_AI_CANONNAME) ? (canon ? canon : node) : NULL);
            *tail = ai;
            tail = &ai->ai_next;
        }
    }
    free(addrs);
    free(canon);
    *res = head;
    return head ? 0 : G_EAI_NODATA;
}

/* libcore's InetAddress asks through this, naming the network (which here is the one there is). */
static int g_android_getaddrinfofornet(const char *node, const char *service, const g_addrinfo *hints, unsigned netid, unsigned mark, g_addrinfo **res)
{
    (void)netid;
    (void)mark;
    return g_getaddrinfo(node, service, hints, res);
}

static const char *g_gai_strerror(int code) { return eai_text(code); }

static int g_getnameinfo(const void *sa, u32 salen, char *host, size_t hostlen, char *serv, size_t servlen, int flags)
{
    mg_sockaddr a;
    char text[1025];
    int e;
    if (!sa) return G_EAI_FAIL;
    if ((e = mg_net_sockaddr_in(sa, salen, &a)) != 0 || !a.family) return e == GE_AFNOSUPPORT || !a.family ? G_EAI_FAMILY : G_EAI_FAIL;
    if (serv && servlen) {
        const char *name = (flags & G_NI_NUMERICSERV) ? NULL : service_name(a.port, (flags & G_NI_DGRAM) != 0);
        if (name) mg_strlcpy(text, name, sizeof(text));
        else snprintf(text, sizeof(text), "%u", (unsigned)a.port);
        if (strlen(text) + 1 > servlen) return G_EAI_OVERFLOW;
        strcpy(serv, text);
    }
    if (host && hostlen) {
        bool done = false;
        if (!(flags & G_NI_NUMERICHOST)) {
            /* The names Android knows without asking, and then the host's resolver. */
            if (a.family == MG_AF_INET && a.addr[0] == 127 && !a.addr[1] && !a.addr[2] && a.addr[3] == 1) {
                mg_strlcpy(text, "localhost", sizeof(text));
                done = true;
            } else if (a.family == MG_AF_INET6 && is_loopback_v6(a.addr)) {
                mg_strlcpy(text, "ip6-localhost", sizeof(text));
                done = true;
            } else {
                done = mg_net_name_of(&a, text, sizeof(text)) == MG_EAI_OK;
            }
            if (done && (flags & G_NI_NOFQDN)) {
                char *dot = strchr(text, '.');
                if (dot) *dot = 0;
            }
        }
        if (!done) {
            if (flags & G_NI_NAMEREQD) return G_EAI_NONAME;
            g_inet_ntop(a.family == MG_AF_INET6 ? G_AF_INET6 : G_AF_INET, a.addr, text, sizeof(text));
            if (a.family == MG_AF_INET6 && a.scope_id) snprintf(text + strlen(text), sizeof(text) - strlen(text), "%%%u", (unsigned)a.scope_id);
        }
        if (strlen(text) + 1 > hostlen) return G_EAI_OVERFLOW;
        strcpy(host, text);
    }
    return 0;
}

/* ------------------------------------------------- gethostbyname and kin */

#define HOST_MAX_ADDRS 16
#define HOST_ROOM 2048

/* What the plain calls fill, one for each thread, as bionic keeps it: the hostent, and room after it for what it points to. */
typedef struct host_store {
    g_hostent ent;
    void *align;
} host_store;

/*
 * res_search: a DNS query's raw answer, which the host's resolver here does not give (it answers by name: getaddrinfo).
 * -1 and NO_RECOVERY, and the caller goes another way. Go's net package links it, for its cgo resolver's LookupTXT and
 * the like: WhatsApp's libgojni.so imports it, and an import not provided is a stub that ends the app when called.
 */
static int g_res_search(const char *name, int cls, int type, u8 *answer, int anslen)
{
    (void)name; (void)cls; (void)type; (void)answer; (void)anslen;
    mg_note_once("res_search: raw DNS queries are not answered here; the caller is told NO_RECOVERY");
    t_h_errno = G_NO_RECOVERY;
    return -1;
}

static int h_errno_of(int eai) { return eai == G_EAI_AGAIN ? G_TRY_AGAIN : eai == G_EAI_NODATA ? G_NO_DATA : eai == G_EAI_FAIL ? G_NO_RECOVERY : G_HOST_NOT_FOUND; }

/* Fills a hostent into `buf` (its own pointers into the same buffer): false when it does not fit. */
static bool host_fill(g_hostent *ent, u8 *buf, size_t size, const char *name, int af, const mg_sockaddr *addrs, int count)
{
    size_t len = af == G_AF_INET6 ? 16 : 4, need, name_len = strlen(name) + 1, at = 0, pad = (sizeof(char *) - (uintptr_t)buf % sizeof(char *)) % sizeof(char *);
    char **list;
    int i;
    if (count > HOST_MAX_ADDRS) count = HOST_MAX_ADDRS;
    need = pad + sizeof(char *) * (size_t)(count + 2) + len * (size_t)count + name_len;
    if (!buf || size < need) return false;
    buf += pad;
    /* The pointer arrays first, where they are aligned. */
    list = (char **)buf;
    at = sizeof(char *) * (size_t)(count + 2);
    for (i = 0; i < count; i++) {
        const u8 *a = addrs[i].addr;
        u8 mapped[16];
        if (af == G_AF_INET6 && addrs[i].family == MG_AF_INET) {
            memset(mapped, 0, 16);
            mapped[10] = mapped[11] = 0xFF;
            memcpy(mapped + 12, addrs[i].addr, 4);
            a = mapped;
        }
        memcpy(buf + at, a, len);
        list[i] = (char *)buf + at;
        at += len;
    }
    list[count] = NULL;
    list[count + 1] = NULL;                    /* the aliases: none */
    memcpy(buf + at, name, name_len);
    ent->h_name = (char *)buf + at;
    ent->h_aliases = &list[count + 1];
    ent->h_addrtype = af;
    ent->h_length = (int)len;
    ent->h_addr_list = list;
    return true;
}

/* gethostbyname2_r's work: 0 with *result, or ERANGE; a name not found is 0 with *result NULL and *herr set. */
static int host_by_name(const char *name, int af, g_hostent *ent, u8 *buf, size_t size, g_hostent **result, int *herr)
{
    mg_sockaddr *addrs = NULL, *kept;
    char *canon = NULL;
    int count = 0, e, n = 0, i;
    *result = NULL;
    if (af != G_AF_INET && af != G_AF_INET6) {
        *herr = G_NO_RECOVERY;
        mg_set_errno(GE_AFNOSUPPORT);
        return 0;
    }
    if (!name) {
        *herr = G_HOST_NOT_FOUND;
        return 0;
    }
    e = addresses_of(name, af, false, false, true, &addrs, &count, &canon);
    if (e) {
        *herr = h_errno_of(e);
        return 0;
    }
    /* (Of the family asked for: an IPv4 answer to an IPv6 question is given as ::ffff:a.b.c.d.) */
    kept = (mg_sockaddr *)mg_alloc(sizeof(mg_sockaddr) * (size_t)(count ? count : 1));
    for (i = 0; i < count; i++)
        if (af == G_AF_INET6 || addrs[i].family == MG_AF_INET) kept[n++] = addrs[i];
    free(addrs);
    if (!n) {
        free(kept);
        free(canon);
        *herr = G_NO_DATA;
        return 0;
    }
    if (!host_fill(ent, buf, size, canon ? canon : name, af, kept, n)) {
        free(kept);
        free(canon);
        *herr = G_NO_RECOVERY;
        return GE_RANGE;
    }
    free(kept);
    free(canon);
    *herr = 0;
    *result = ent;
    return 0;
}

static MG_THREAD_LOCAL host_store *host_result;
#ifdef MG_WP81
static void MG_HOSTCB host_result_end(void *value)
{
    host_result = NULL;
    free(value);
}
#endif

static host_store *store_of_thread(void)
{
    if (host_result) return host_result;
    host_result = (host_store *)mg_alloc(sizeof(host_store) + HOST_ROOM);
#ifdef MG_WP81
    /* The legacy resolver's borrowed result is valid until the next
       lookup on this thread. Release it even on threads Windows created. */
    static mg_lock lock = MG_LOCK_INIT;
    static bool ready;
    static u32 key;
    mg_lock_acquire(&lock);
    if (!ready) {
        key = mg_tls_alloc_ending(host_result_end);
        ready = true;
    }
    mg_lock_release(&lock);
    mg_tls_set_ending(key, host_result);
#endif
    return host_result;
}

static g_hostent *g_gethostbyname2(const char *name, int af)
{
    host_store *s = store_of_thread();
    g_hostent *r = NULL;
    int herr = 0;
    host_by_name(name, af, &s->ent, (u8 *)(s + 1), HOST_ROOM, &r, &herr);
    t_h_errno = herr;
    return r;
}

static g_hostent *g_gethostbyname(const char *name) { return g_gethostbyname2(name, G_AF_INET); }

static int g_gethostbyname2_r(const char *name, int af, g_hostent *ent, char *buf, size_t size, g_hostent **result, int *herr)
{
    int dummy, r;
    if (!herr) herr = &dummy;
    r = host_by_name(name, af, ent, (u8 *)buf, size, result, herr);
    if (r) mg_set_errno(r);
    return r;
}

static int g_gethostbyname_r(const char *name, g_hostent *ent, char *buf, size_t size, g_hostent **result, int *herr)
{
    return g_gethostbyname2_r(name, G_AF_INET, ent, buf, size, result, herr);
}

static g_hostent *g_android_gethostbynamefornet(const char *name, int af, unsigned netid, unsigned mark)
{
    (void)netid;
    (void)mark;
    return g_gethostbyname2(name, af);
}

static int host_by_addr(const void *addr, u32 len, int af, g_hostent *ent, u8 *buf, size_t size, g_hostent **result, int *herr)
{
    mg_sockaddr a;
    char name[1025];
    *result = NULL;
    memset(&a, 0, sizeof(a));
    if (!addr || (af == G_AF_INET && len < 4) || (af == G_AF_INET6 && len < 16) || (af != G_AF_INET && af != G_AF_INET6)) {
        *herr = G_NO_RECOVERY;
        mg_set_errno(af != G_AF_INET && af != G_AF_INET6 ? GE_AFNOSUPPORT : GE_INVAL);
        return 0;
    }
    a.family = af == G_AF_INET6 ? MG_AF_INET6 : MG_AF_INET;
    memcpy(a.addr, addr, af == G_AF_INET6 ? 16 : 4);
    if (af == G_AF_INET && a.addr[0] == 127 && a.addr[3] == 1 && !a.addr[1] && !a.addr[2]) mg_strlcpy(name, "localhost", sizeof(name));
    else if (af == G_AF_INET6 && is_loopback_v6(a.addr)) mg_strlcpy(name, "ip6-localhost", sizeof(name));
    else if (mg_net_name_of(&a, name, sizeof(name)) != MG_EAI_OK) {
        *herr = G_HOST_NOT_FOUND;
        return 0;
    }
    if (!host_fill(ent, buf, size, name, af, &a, 1)) {
        *herr = G_NO_RECOVERY;
        return GE_RANGE;
    }
    *herr = 0;
    *result = ent;
    return 0;
}

static g_hostent *g_gethostbyaddr(const void *addr, u32 len, int af)
{
    host_store *s = store_of_thread();
    g_hostent *r = NULL;
    int herr = 0;
    host_by_addr(addr, len, af, &s->ent, (u8 *)(s + 1), HOST_ROOM, &r, &herr);
    t_h_errno = herr;
    return r;
}

static int g_gethostbyaddr_r(const void *addr, u32 len, int af, g_hostent *ent, char *buf, size_t size, g_hostent **result, int *herr)
{
    int dummy, r;
    if (!herr) herr = &dummy;
    r = host_by_addr(addr, len, af, ent, (u8 *)buf, size, result, herr);
    if (r) mg_set_errno(r);
    return r;
}

static const char *g_hstrerror(int code)
{
    switch (code) {
    case 0: return "No error";
    case G_HOST_NOT_FOUND: return "Unknown host";
    case G_TRY_AGAIN: return "Host name lookup failure";
    case G_NO_RECOVERY: return "Unknown server error";
    case G_NO_DATA: return "No address associated with name";
    default: return "Unknown resolver error";
    }
}

static void g_herror(const char *s)
{
    mg_warn("%s%s%s", s && *s ? s : "", s && *s ? ": " : "", g_hstrerror(t_h_errno));
}

/* -------------------------------------- networks, and Android's DnsResolver
 *
 * libandroid's <android/multinetwork.h>. A network is named by its handle: Android's netId shifted up 32 bits over the
 * magic 0xcafed00d (android.net.Network.getNetworkHandle), or 0, NETWORK_UNSPECIFIED, for the default one. Megler has one
 * network at a time (its netId, 100 and up, is the core's mg_network's): every handle of Android's form names the one there
 * is -- an app's own sockets reach what Windows reaches --, 0 names it, and anything else is no handle
 * -- ENONET for a query, EINVAL for the rest -- as Android's libandroid checks it.
 *
 * DnsResolver's queries (API 29): android_res_nquery (a name, a class, a type) and android_res_nsend (a query as the app
 * made it) give a descriptor at once, which becomes readable when the answer is there; android_res_nresult reads it -- the
 * rcode, or a -errno, then the answer as the DNS server sent it -- and closes it; android_res_cancel closes it unread. On
 * Android the descriptor is a socket to netd's dnsproxyd, which sends the query to the network's DNS servers and writes
 * back, as big-endian 32-bit numbers, the rcode (or -errno) and the answer's length, then the answer. Here the descriptor
 * is one of the layer's own (dns_ops), which reads the same, and the question is put to Windows' own resolver
 * (mg_net_resolve, GetAddrInfoW: the phone's DNS servers, its VPN, its hosts file and its cache) on a thread of the
 * core's, never the caller's. Its answer is written as a DNS server would have written it: the query's id and question,
 * A or AAAA records of the addresses Windows gave for the name (TTL 60 seconds: Windows does not say the records' own,
 * and a minute is what Chrome keeps a system resolver's answer for), NXDOMAIN for a name Windows says does not exist,
 * NOERROR with no records for a name without an address of that family and for every other type (HTTPS, SVCB, TXT:
 * Windows' resolver answers addresses only), SERVFAIL when it could not tell.
 *
 * Chrome 158 asks its names this way (net's resolver calls android_res_nquery for each name and type, then
 * android_res_nresult). Before these were here, the loader's stub for a missing import answered 0, Chrome read standard
 * input for its answers, and every site failed with DNS_PROBE_FINISHED_NXDOMAIN while Google Play services in the same
 * process resolved through getaddrinfo (the HP Elite x3 on 775).
 */

#define G_ENONET 64
#define G_EREMOTEIO 121
#define G_O_CLOEXEC 02000000
#define G_S_IFSOCK 0140000u
#define G_POLLIN 0x1
#define G_POLLHUP 0x10
#define G_POLLRDNORM 0x40
#define G_POLLRDHUP 0x2000

#define NET_HANDLE_MAGIC 0xcafed00du
/* The longest query android_res_nsend takes: netd's commands are at most 4096 bytes, the query in them base64. */
#define DNS_SEND_MAX 3060u
/* Threads that ask Windows at once; more queries wait for one of them. Chrome asks three types of each name of a page. */
#define DNS_WORKERS 8
#define DNS_TTL 60

enum { DNS_NOERROR = 0, DNS_FORMERR = 1, DNS_SERVFAIL = 2, DNS_NXDOMAIN = 3, DNS_NOTIMP = 4 };
enum { DNS_TYPE_A = 1, DNS_TYPE_AAAA = 28, DNS_CLASS_IN = 1 };

static mg_lock g_net_lock = MG_LOCK_NAMED("the resolver's lock");
static u64 g_proc_network, g_proc_dns_network;   /* android_setprocnetwork's and android_setprocdns's, under g_net_lock */

static bool net_handle_ok(u64 handle) { return !handle || (u32)handle == NET_HANDLE_MAGIC; }

static int g_android_getaddrinfofornetwork(u64 network, const char *node, const char *service, const g_addrinfo *hints, g_addrinfo **res)
{
    if (!net_handle_ok(network)) {
        mg_set_errno(GE_INVAL);
        return G_EAI_SYSTEM;
    }
    return g_getaddrinfo(node, service, hints, res);
}

/* A socket is on the one network already: what is checked is the handle, and that the descriptor is open. */
static int g_android_setsocknetwork(u64 network, int fd)
{
    void *held;
    if (!net_handle_ok(network)) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    held = mg_fd_ref(fd);
    if (!held) return -1;                         /* (EBADF, set by mg_fd_ref) */
    mg_fd_let_go(held);
    return 0;
}

static int set_proc_network(u64 network, u64 *where)
{
    if (!net_handle_ok(network)) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    mg_lock_acquire(&g_net_lock);
    *where = network;
    mg_lock_release(&g_net_lock);
    return 0;
}

static int get_proc_network(u64 *network, const u64 *where)
{
    if (!network) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    mg_lock_acquire(&g_net_lock);
    *network = *where;
    mg_lock_release(&g_net_lock);
    return 0;
}

static int g_android_setprocnetwork(u64 network) { return set_proc_network(network, &g_proc_network); }
static int g_android_getprocnetwork(u64 *network) { return get_proc_network(network, &g_proc_network); }
static int g_android_setprocdns(u64 network) { return set_proc_network(network, &g_proc_dns_network); }
static int g_android_getprocdns(u64 *network) { return get_proc_network(network, &g_proc_dns_network); }

static void put16(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 8);
    p[1] = (u8)v;
}

static void put32(u8 *p, u32 v)
{
    put16(p, v >> 16);
    put16(p + 2, v);
}

static u32 get16(const u8 *p) { return ((u32)p[0] << 8) | p[1]; }

/*
 * A name as text into its labels on the wire, as res_mkquery writes it (BIND's ns_name_pton): "\." a dot within a label,
 * "\DDD" a byte by its decimal number, a dot at the end or none. Its length, the root's zero included, or -1 for a name
 * that has no such form: an empty label, one longer than 63 bytes, more than 255 bytes in all.
 */
static int dns_name_to_wire(const char *s, u8 *out, u32 cap)
{
    u32 w = 0;
    if (!s || cap < 1) return -1;
    if (s[0] == '.' && !s[1]) s++;                /* the root, "." */
    while (*s) {
        u32 at = w++, n = 0;
        while (*s && *s != '.') {
            u32 c = (u8)*s++;
            if (c == '\\') {
                if (s[0] >= '0' && s[0] <= '9') {
                    if (!(s[1] >= '0' && s[1] <= '9' && s[2] >= '0' && s[2] <= '9')) return -1;
                    c = (u32)((s[0] - '0') * 100 + (s[1] - '0') * 10 + (s[2] - '0'));
                    if (c > 255) return -1;
                    s += 3;
                } else if (*s) {
                    c = (u8)*s++;
                } else {
                    return -1;
                }
            }
            if (++n > 63 || w + 1 >= cap || w + 1 >= 255) return -1;
            out[w++] = (u8)c;
        }
        if (!n) return -1;
        out[at] = (u8)n;
        if (*s == '.') s++;
    }
    if (w >= cap) return -1;
    out[w++] = 0;
    return (int)w;
}

/* res_mkquery's query: a random id, recursion desired, the one question. Its length, or -1. */
static int dns_make_query(const char *dname, int ns_class, int ns_type, u8 *out, u32 cap)
{
    u16 id = 0;
    int n;
    if (cap < 12 + 1 + 4) return -1;
    n = dns_name_to_wire(dname, out + 12, cap - 12 - 4);
    if (n < 0) return -1;
    mg_random(&id, sizeof(id));
    memset(out, 0, 12);
    put16(out, id);
    put16(out + 2, 0x0100);                       /* RD */
    put16(out + 4, 1);                            /* one question */
    put16(out + 12 + n, (u32)ns_type);
    put16(out + 14 + n, (u32)ns_class);
    return 12 + n + 4;
}

/* A query's header and first question, as the server reads them. */
typedef struct dns_question {
    u32 id, flags, type, cls;
    u8 name[256];                                 /* the name's labels, uncompressed, the root's zero at the end */
    u32 name_len;
    char text[256];                               /* as Windows' resolver is asked it: the labels joined by dots */
    bool text_ok;                                 /* false: a label holds what no host name has (a dot, a space, a control byte) */
} dns_question;

/* False for what is no query: shorter than a header, no question, a name that runs off the end or loops. */
static bool dns_parse(const u8 *m, u32 len, dns_question *q)
{
    u32 at = 12, end = 0, jumps = 0, t = 0;
    memset(q, 0, sizeof(*q));
    if (!m || len < 12 || (get16(m + 2) & 0x8000) || get16(m + 4) == 0) return false;
    q->id = get16(m);
    q->flags = get16(m + 2);
    q->text_ok = true;
    for (;;) {
        u32 c, i;
        if (at >= len) return false;
        c = m[at];
        if ((c & 0xC0) == 0xC0) {
            /* (A pointer, which res_mkquery never writes in a question, but a query made by hand may.) */
            if (at + 1 >= len || ++jumps > 32) return false;
            if (!end) end = at + 2;
            at = ((c & 0x3F) << 8) | m[at + 1];
            continue;
        }
        if (c & 0xC0) return false;
        if (!c) break;
        if (at + 1 + c > len || q->name_len + 1 + c + 1 > 255) return false;
        q->name[q->name_len++] = (u8)c;
        memcpy(q->name + q->name_len, m + at + 1, c);
        q->name_len += c;
        if (t) q->text[t++] = '.';
        for (i = 0; i < c; i++) {
            u8 ch = m[at + 1 + i];
            if (ch <= ' ' || ch >= 0x7F || ch == '.' || ch == '\\' || ch == '%') q->text_ok = false;
            q->text[t++] = (char)ch;
        }
        at += 1 + c;
    }
    q->name[q->name_len++] = 0;
    q->text[t] = 0;
    at = end ? end : at + 1;
    if (at + 4 > len) return false;
    q->type = get16(m + at);
    q->cls = get16(m + at + 2);
    return true;
}

/* The rcode of the answer to `q` from what Windows' resolver said of its name (MG_EAI_*). */
static int dns_rcode(const dns_question *q, int host_eai)
{
    if (((q->flags >> 11) & 0xF) != 0 || q->cls != DNS_CLASS_IN) return DNS_NOTIMP;   /* a query that is not QUERY, a class that is not IN */
    switch (host_eai) {
    case MG_EAI_OK: case MG_EAI_NODATA: return DNS_NOERROR;
    case MG_EAI_NONAME: return DNS_NXDOMAIN;
    default: return DNS_SERVFAIL;
    }
}

static u32 dns_answer_size(const dns_question *q, int count) { return 12 + q->name_len + 4 + (u32)count * (12 + 16); }

/* The server's answer into `out` (dns_answer_size bytes): its length. *records: how many addresses it holds. */
static u32 dns_build(const dns_question *q, int rcode, const mg_sockaddr *addrs, int count, u8 *out, int *records)
{
    int family = q->type == DNS_TYPE_A ? MG_AF_INET : q->type == DNS_TYPE_AAAA ? MG_AF_INET6 : -1, i, an = 0;
    u32 n = 12;
    memset(out, 0, 12);
    put16(out, q->id);
    /* QR, the query's opcode and RD, RA, the rcode. */
    put16(out + 2, 0x8000 | (q->flags & 0x7800) | (q->flags & 0x0100) | 0x0080 | (u32)rcode);
    put16(out + 4, 1);
    memcpy(out + n, q->name, q->name_len);
    n += q->name_len;
    put16(out + n, q->type);
    put16(out + n + 2, q->cls);
    n += 4;
    for (i = 0; rcode == DNS_NOERROR && i < count; i++) {
        u32 len = family == MG_AF_INET ? 4 : 16;
        if (addrs[i].family != family) continue;
        put16(out + n, 0xC00C);                   /* the name: the question's, at 12 */
        put16(out + n + 2, q->type);
        put16(out + n + 4, DNS_CLASS_IN);
        put32(out + n + 6, DNS_TTL);
        put16(out + n + 10, len);
        memcpy(out + n + 12, addrs[i].addr, len);
        n += 12 + len;
        an++;
    }
    put16(out + 6, (u32)an);
    if (records) *records = an;
    return n;
}

int mg_net_dns_answer(const u8 *query, u32 qlen, int host_eai, const mg_sockaddr *addrs, int count, u8 **out, int *rcode)
{
    dns_question q;
    u32 n;
    *out = NULL;
    if (!dns_parse(query, qlen, &q)) return -1;
    *rcode = dns_rcode(&q, host_eai);
    *out = (u8 *)mg_alloc(dns_answer_size(&q, count));
    n = dns_build(&q, *rcode, addrs, count, *out, NULL);
    return (int)n;
}

static const char *dns_rcode_name(int rcode)
{
    static const char *const names[] = { "NOERROR", "FORMERR", "SERVFAIL", "NXDOMAIN", "NOTIMP", "REFUSED" };
    return rcode >= 0 && rcode < (int)MG_COUNT(names) ? names[rcode] : "an rcode";
}

/* A query asked through a descriptor, held by the descriptor and by the lookup until both are done with it. */
typedef struct dns_query {
    volatile i32 refs;
    volatile i32 done;                            /* `wire` holds what the descriptor reads */
    volatile i32 closed;                          /* the descriptor is gone: nobody wants the answer */
    dns_question q;
    u8 *wire;                                     /* dnsproxyd's: the rcode or -errno (big-endian), the answer's length, the answer */
    u32 wire_len, read_at;                        /* (read_at under g_net_lock) */
    struct dns_query *next;                       /* in the queue of the lookups' threads */
} dns_query;

static dns_query *g_dns_head, *g_dns_tail;        /* waiting for a thread, under g_net_lock */
static int g_dns_threads;

static void dns_unref(dns_query *d)
{
    if (mg_atomic_add(&d->refs, -1) != 0) return;
    free(d->wire);
    free(d);
}

/* The outcome, there for the descriptor to read: `result` the rcode (with the answer) or a -errno (alone). */
static void dns_finish(dns_query *d, int result, const u8 *answer, u32 len)
{
    u32 n = result < 0 ? 4 : 8 + len;
    u8 *w = (u8 *)mg_alloc(n);
    put32(w, (u32)result);
    if (result >= 0) {
        put32(w + 4, len);
        memcpy(w + 8, answer, len);
    }
    d->wire = w;
    d->wire_len = n;
    mg_atomic_xchg(&d->done, 1);
    mg_fd_notify();
}

/* The first query of the process, and the first that found no address, in the log; every one with the flag trace-net. */
static void dns_said(const dns_question *q, int rcode, int records, u64 began)
{
    static volatile i32 first, first_failed;
    unsigned ms = (unsigned)((mg_time_monotonic_ns() - began) / 1000000u);
    if (!first && !mg_atomic_xchg(&first, 1))
        mg_info("network: the first DNS query the app made through Android's DnsResolver (android_res_nquery), \"%.100s\" type %u, was answered "
                "%s with %d record%s from the host's resolver after %u ms", q->text, (unsigned)q->type, dns_rcode_name(rcode), records, records == 1 ? "" : "s", ms);
    if (rcode != DNS_NOERROR && !first_failed && !mg_atomic_xchg(&first_failed, 1))
        mg_info("network: the first DnsResolver query answered %s: \"%.100s\" type %u, after %u ms", dns_rcode_name(rcode), q->text, (unsigned)q->type, ms);
    mg_net_trace("DnsResolver: \"%s\" type %u class %u: %s, %d record%s, after %u ms", q->text, (unsigned)q->type, (unsigned)q->cls, dns_rcode_name(rcode),
                 records, records == 1 ? "" : "s", ms);
}

/* The lookup of one query, on a thread of the core's. */
static void dns_lookup(dns_query *d)
{
    const dns_question *q = &d->q;
    mg_sockaddr *addrs = NULL;
    int count = 0, host_eai = MG_EAI_NODATA, rcode, records = 0;
    u64 began = mg_time_monotonic_ns();
    u8 *answer;
    u32 n;
    if (((q->flags >> 11) & 0xF) != 0 || q->cls != DNS_CLASS_IN) {
        /* (Nothing to ask: dns_rcode says NOTIMP.) */
    } else if (!q->text_ok) {
        host_eai = MG_EAI_FAIL;                   /* a name Windows cannot be asked */
    } else if (q->text[0]) {
        /* Both families at once, whatever the type: whether the name exists at all decides NXDOMAIN against NOERROR. */
        host_eai = mg_net_resolve(q->text, 0, 0, &addrs, &count, NULL);
    }
    rcode = dns_rcode(q, host_eai);
    answer = (u8 *)mg_alloc(dns_answer_size(q, count));
    n = dns_build(q, rcode, addrs, count, answer, &records);
    free(addrs);
    dns_said(q, rcode, records, began);
    dns_finish(d, rcode, answer, n);
    free(answer);
}

static MG_HOSTCB void dns_thread(void *arg)
{
    (void)arg;
    for (;;) {
        dns_query *d;
        mg_lock_acquire(&g_net_lock);
        d = g_dns_head;
        if (d) {
            g_dns_head = d->next;
            if (!g_dns_head) g_dns_tail = NULL;
        } else {
            g_dns_threads--;
        }
        mg_lock_release(&g_net_lock);
        if (!d) return;
        if (!d->closed) dns_lookup(d);
        dns_unref(d);
    }
}

static i32 dns_read(void *obj, void *buf, u32 n, bool nonblock)
{
    dns_query *d = (dns_query *)obj;
    u32 left;
    if (!d->done) {
        if (nonblock) {
            mg_set_errno(GE_AGAIN);
            return -1;
        }
        mg_fd_lock();
        while (!d->done) {
            if (mg_fd_wait_locked(0) == MG_FD_INTERRUPTED) {
                mg_fd_unlock();
                mg_set_errno(GE_INTR);
                return -1;
            }
        }
        mg_fd_unlock();
    }
    mg_lock_acquire(&g_net_lock);
    left = d->wire_len - d->read_at;
    if (n > left) n = left;
    memcpy(buf, d->wire + d->read_at, n);
    d->read_at += n;
    mg_lock_release(&g_net_lock);
    return (i32)n;                                /* (0 once all is read: dnsproxyd has closed its end) */
}

/* The app's end was shut for writing when the query went (shutdown(SHUT_WR) in libnetd_client). */
static i32 dns_write(void *obj, const void *buf, u32 n, bool nonblock)
{
    (void)obj; (void)buf; (void)n; (void)nonblock;
    mg_set_errno(GE_PIPE);
    return -1;
}

/* Nothing until the answer is there; then readable and hung up, as the socket is once dnsproxyd has written and closed it. */
static int dns_poll(void *obj, int events)
{
    (void)events;
    return ((dns_query *)obj)->done ? G_POLLIN | G_POLLRDNORM | G_POLLRDHUP | G_POLLHUP : 0;
}

static int dns_readable(void *obj)
{
    dns_query *d = (dns_query *)obj;
    int n = 0;
    if (!d->done) return 0;
    mg_lock_acquire(&g_net_lock);
    n = (int)(d->wire_len - d->read_at);
    mg_lock_release(&g_net_lock);
    return n;
}

static void dns_close(void *obj)
{
    dns_query *d = (dns_query *)obj;
    mg_atomic_xchg(&d->closed, 1);
    dns_unref(d);
}

static const mg_fd_ops k_dns_ops = { dns_read, dns_write, dns_poll, dns_readable, NULL, dns_close, NULL, G_S_IFSOCK, true };

/* A query on its way: the descriptor, or -errno. One that is no query is answered at once with -EINVAL, as DnsResolver answers it. */
static int dns_send(const u8 *msg, u32 len)
{
    dns_query *d = (dns_query *)mg_alloc(sizeof(*d));
    bool start = false, asked;
    int fd;
    memset(d, 0, sizeof(*d));
    asked = dns_parse(msg, len, &d->q);
    if (!asked) dns_finish(d, -GE_INVAL, NULL, 0);
    /* The descriptor's hold, and the lookup's (taken before the app can close the descriptor, and `d` with it). */
    d->refs = asked ? 2 : 1;
    fd = mg_fd_register_with(&k_dns_ops, d, 2 | G_O_CLOEXEC);
    if (fd < 0) {
        int e = *mg_errno_ptr();
        free(d->wire);
        free(d);
        return -(e ? e : GE_MFILE);
    }
    if (!asked) return fd;
    mg_lock_acquire(&g_net_lock);
    if (g_dns_tail) g_dns_tail->next = d;
    else g_dns_head = d;
    g_dns_tail = d;
    if (g_dns_threads < DNS_WORKERS) {
        g_dns_threads++;
        start = true;
    }
    mg_lock_release(&g_net_lock);
    if (start) {
        mg_thread *t = mg_thread_start(dns_thread, NULL, 128u << 10, "dns resolver");
        if (t) mg_thread_detach(t);
        else dns_thread(NULL);                    /* (no thread to be had: asked here, which waits, but answers) */
    }
    return fd;
}

static int g_res_nquery(u64 network, const char *dname, int ns_class, int ns_type, u32 flags)
{
    u8 msg[12 + 256 + 4];
    int len;
    (void)flags;                                  /* (ANDROID_RESOLV_NO_RETRY and the cache's: Windows' resolver has its own ways) */
    if (!net_handle_ok(network)) return -G_ENONET;
    len = dns_make_query(dname, ns_class, ns_type, msg, sizeof(msg));
    if (len < 0) return -GE_MSGSIZE;              /* (res_mkquery failed: what libnetd_client then answers) */
    return dns_send(msg, (u32)len);
}

static int g_res_nsend(u64 network, const u8 *msg, size_t msglen, u32 flags)
{
    (void)flags;
    if (!net_handle_ok(network)) return -G_ENONET;
    if (msglen > DNS_SEND_MAX) return -GE_MSGSIZE;
    return dns_send(msg, (u32)msglen);
}

/* A big-endian 32-bit number read from the descriptor, as libnetd_client's readBE32: false on a short read. */
static bool dns_read_be32(int fd, i32 *out)
{
    u8 b[4];
    i32 n;
    do n = mg_fd_read(fd, b, 4);
    while (n < 0 && *mg_errno_ptr() == GE_INTR);
    if (n < 4) return false;
    *out = (i32)(((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3]);
    return true;
}

/* libnetd_client's resNetworkResult: whatever happens, the descriptor is closed. */
static int g_res_nresult(int fd, int *rcode, u8 *answer, size_t anslen)
{
    i32 result = 0, size = 0;
    int r = 0;
    if (!dns_read_be32(fd, &result)) {
        r = *mg_errno_ptr() ? -*mg_errno_ptr() : -GE_IO;
    } else if (result < 0) {
        r = result;
    } else {
        if (rcode) *rcode = result;
        if (!dns_read_be32(fd, &size) || size < 0) {
            r = -G_EREMOTEIO;
        } else if (anslen < (size_t)size) {
            r = -GE_MSGSIZE;
        } else {
            u32 got = 0;
            while (got < (u32)size) {
                i32 n = mg_fd_read(fd, answer + got, (u32)size - got);
                if (n < 0 && *mg_errno_ptr() == GE_INTR) continue;
                if (n <= 0) {
                    r = n < 0 ? -*mg_errno_ptr() : -1;
                    break;
                }
                got += (u32)n;
            }
            if (!r) r = size;
        }
    }
    mg_fd_close(fd);
    return r;
}

static void g_res_cancel(int fd) { mg_fd_close(fd); }

/* in6addr_any and in6addr_loopback: the C library's two constant IPv6 addresses (::, ::1), which code takes the address of. */
static const u8 g_in6addr_any[16] = { 0 };
static const u8 g_in6addr_loopback[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };

const mg_sym mg_tab_netdb[] = {
    MG_DATA("in6addr_any", g_in6addr_any), MG_DATA("in6addr_loopback", g_in6addr_loopback),
    MG_WRAP("res_search", g_res_search), MG_WRAP("getaddrinfo", g_getaddrinfo), MG_WRAP("android_getaddrinfofornet", g_android_getaddrinfofornet), MG_WRAP("freeaddrinfo", g_freeaddrinfo),
    MG_WRAP("gai_strerror", g_gai_strerror), MG_WRAP("getnameinfo", g_getnameinfo),
    MG_WRAP("gethostbyname", g_gethostbyname), MG_WRAP("gethostbyname2", g_gethostbyname2), MG_WRAP("gethostbyname_r", g_gethostbyname_r),
    MG_WRAP("gethostbyname2_r", g_gethostbyname2_r), MG_WRAP("android_gethostbynamefornet", g_android_gethostbynamefornet),
    MG_WRAP("gethostbyaddr", g_gethostbyaddr), MG_WRAP("gethostbyaddr_r", g_gethostbyaddr_r), MG_WRAP("__get_h_errno", g_h_errno_ptr),
    MG_WRAP("hstrerror", g_hstrerror), MG_WRAP("herror", g_herror),
    MG_WRAP("android_getaddrinfofornetwork", g_android_getaddrinfofornetwork), MG_WRAP("android_setsocknetwork", g_android_setsocknetwork),
    MG_WRAP("android_setprocnetwork", g_android_setprocnetwork), MG_WRAP("android_getprocnetwork", g_android_getprocnetwork),
    MG_WRAP("android_setprocdns", g_android_setprocdns), MG_WRAP("android_getprocdns", g_android_getprocdns),
    MG_WRAP("android_res_nquery", g_res_nquery), MG_WRAP("android_res_nsend", g_res_nsend), MG_WRAP("android_res_nresult", g_res_nresult),
    MG_WRAP("android_res_cancel", g_res_cancel),
    MG_WRAP("getservbyname", g_getservbyname), MG_WRAP("getservbyport", g_getservbyport), MG_WRAP("getprotobyname", g_getprotobyname),
    MG_WRAP("getprotobynumber", g_getprotobynumber),
    MG_WRAP("htonl", g_htonl), MG_WRAP("ntohl", g_htonl), MG_WRAP("htons", g_htons), MG_WRAP("ntohs", g_htons),
    MG_WRAP("inet_addr", g_inet_addr), MG_WRAP("inet_aton", g_inet_aton), MG_WRAP("inet_pton", g_inet_pton), MG_WRAP("inet_ntop", g_inet_ntop),
    MG_WRAP("inet_ntoa", g_inet_ntoa),
    MG_WRAP("getifaddrs", g_getifaddrs), MG_WRAP("freeifaddrs", g_freeifaddrs), MG_WRAP("if_nametoindex", g_if_nametoindex),
    MG_WRAP("if_indextoname", g_if_indextoname), MG_WRAP("if_nameindex", g_if_nameindex), MG_WRAP("if_freenameindex", g_if_freenameindex),
    MG_END
};
