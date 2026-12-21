#include "syscall.h"
#include "fs.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "string.h"
#include "errno.h"

/*
 * High-Throughput In-Kernel Loopback Socket Layer
 * Supports AF_UNIX, AF_INET, AF_INET6 (dual-stack), and AF_NETLINK;
 * SOCK_STREAM, SOCK_DGRAM (true datagram framing + 4-tuple UDP demux),
 * SOCK_SEQPACKET, and SOCK_RAW.
 */

#define AF_UNSPEC   0
#define AF_UNIX     1
#define AF_INET     2
#define AF_INET6    10
#define AF_NETLINK  16

#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOCK_RAW       3
#define SOCK_SEQPACKET 5
#define SOCK_NONBLOCK  04000
#define SOCK_CLOEXEC   02000000

#define IPPROTO_IP     0
#define IPPROTO_ICMP   1
#define IPPROTO_TCP    6
#define IPPROTO_UDP    17
#define IPPROTO_IPV6   41
#define IPPROTO_RAW    255

#define SOCK_STREAM_SMALL_CAP    1024U
#define SOCK_UNIX_STREAM_BUF_CAP 65536U
#define SOCK_UNIX_DGRAM_BUF_CAP  262144U
#define SOCK_STREAM_BUF_CAP      2097152U
#define SOCK_DGRAM_BUF_CAP       2097152U
#define SOCK_ZC_CAP              512U      /* 512 loaned pages = 2 MiB stream zero-copy ring */
#define SOCK_ZC_MASK             (SOCK_ZC_CAP - 1U)
#define DG_ZC_POOL_CAP           2048U     /* 2048 loaned pages = 8 MiB UDP zero-copy ring */
#define DG_ZC_POOL_MASK          (DG_ZC_POOL_CAP - 1U)
#define DGRAM_Q_CAP           1024
#define MAX_UDP_PAYLOAD       65507U
#define MAX_SOCKETS           1024
#define ACCEPT_Q_CAP          128

#define SOL_SOCKET      1
#define SO_REUSEADDR    2
#define SO_TYPE         3
#define SO_ERROR        4
#define SO_DONTROUTE    5
#define SO_BROADCAST    6
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_OOBINLINE    10
#define SO_LINGER       13
#define SO_REUSEPORT    15
#define SO_PASSCRED     16
#define SO_PEERCRED     17
#define SO_RCVLOWAT     18
#define SO_SNDLOWAT     19
#define SO_RCVTIMEO     20
#define SO_SNDTIMEO     21
#define SO_ACCEPTCONN   30
#define SO_SNDBUFFORCE  32
#define SO_RCVBUFFORCE  33
#define SO_PROTOCOL     38
#define SO_DOMAIN       39

#define IP_TOS          1
#define IP_TTL          2
#define IP_HDRINCL      3
#define IP_OPTIONS      4
#define IP_PKTINFO      8
#define IP_MTU_DISCOVER 10
#define IP_RECVERR      11
#define IP_RECVTTL      12
#define IP_RECVTOS      13
#define IP_MTU          14
#define IP_MULTICAST_IF   32
#define IP_MULTICAST_TTL  33
#define IP_MULTICAST_LOOP 34

#define IPV6_ADDRFORM       1
#define IPV6_CHECKSUM       7
#define IPV6_UNICAST_HOPS   16
#define IPV6_MULTICAST_HOPS 18
#define IPV6_MULTICAST_LOOP 19
#define IPV6_MTU_DISCOVER   23
#define IPV6_MTU            24
#define IPV6_RECVERR        25
#define IPV6_V6ONLY         26
#define IPV6_RECVPKTINFO    49
#define IPV6_TCLASS         67

#define TCP_NODELAY      1
#define TCP_MAXSEG       2
#define TCP_CORK         3
#define TCP_KEEPIDLE     4
#define TCP_KEEPINTVL    5
#define TCP_KEEPCNT      6
#define TCP_SYNCNT       7
#define TCP_LINGER2      8
#define TCP_DEFER_ACCEPT 9
#define TCP_WINDOW_CLAMP 10
#define TCP_INFO         11
#define TCP_QUICKACK     12
#define TCP_CONGESTION   13
#define TCP_USER_TIMEOUT 18

#define MSG_OOB        0x0001U
#define MSG_PEEK       0x0002U
#define MSG_TRUNC      0x0020U
#define MSG_DONTWAIT   0x0040U
#define MSG_WAITALL    0x0100U
#define MSG_ERRQUEUE   0x2000U
#define MSG_NOSIGNAL   0x4000U
#define MSG_MORE       0x8000U
#define MSG_WAITFORONE 0x10000U

#define SIOCATMARK     0x8905U
#define SIOCGIFCONF    0x8912U
#define SIOCGIFFLAGS   0x8913U
#define SIOCSIFFLAGS   0x8914U
#define SIOCGIFADDR    0x8915U
#define SIOCGIFNETMASK 0x891BU
#define SIOCGIFMTU     0x8921U
#define SIOCGIFINDEX   0x8933U

#define IFF_UP         0x1
#define IFF_LOOPBACK   0x8
#define IFF_RUNNING    0x40

struct sock_iovec {
    vaddr_t iov_base;
    size_t  iov_len;
};

struct linux_msghdr {
    vaddr_t  msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    vaddr_t  msg_iov;
    size_t   msg_iovlen;
    vaddr_t  msg_control;
    size_t   msg_controllen;
    uint32_t msg_flags;
    uint32_t _pad1;
};
_Static_assert(sizeof(struct linux_msghdr) == 56, "linux_msghdr must be 56 bytes");

struct linux_mmsghdr {
    struct linux_msghdr msg_hdr;
    uint32_t            msg_len;
    uint32_t            _pad;
};
_Static_assert(sizeof(struct linux_mmsghdr) == 64, "linux_mmsghdr must be 64 bytes");

struct linux_ucred {
    int32_t  pid;
    uint32_t uid;
    uint32_t gid;
};

struct sock_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

typedef struct kdgram_meta {
    uint32_t offset;
    uint32_t len;
    uint32_t rx_bytes;      /* Actual bytes stored in rx_buf (head_len + tail_len when ZC, else len) */
    uint32_t zc_idx;        /* Starting ring index in dg_zc_pool */
    uint16_t head_len;      /* Bytes before loaned pages (0 when zc_npages == 0) */
    uint16_t zc_npages;     /* Number of CoW-loaned interior pages */
    int      src_domain;
    uint16_t src_port;
    bool     src_is_v4;
    uint32_t src_ip;
    uint8_t  src_ip6[16];
    char     src_unix_path[108];
    uint16_t src_unix_len;
} kdgram_meta_t;

struct ksocket {
    int      slot;
    int      domain;
    int      type;
    int      protocol;
    bool     nonblock;
    bool     bound;
    bool     reuseaddr;
    bool     reuseport;
    bool     v6only;
    bool     tcp_nodelay;
    bool     listening;
    bool     connected;
    bool     closed;
    bool     peer_closed;
    bool     peer_shut_wr;
    bool     shut_rd;
    bool     shut_wr;
    bool     peer_is_v4;
    bool     local_is_v4;
    int      sndbuf;
    int      rcvbuf;
    int      tcp_maxseg;
    int      ipv6_checksum;
    uint64_t rcvtimeo_ns;
    uint64_t sndtimeo_ns;
    pid_t    cred_pid;
    pid_t    listener_pid;
    uid_t    cred_uid;
    gid_t    cred_gid;
    uint16_t local_port;
    uint32_t local_ip;      /* network byte order */
    uint8_t  local_ip6[16];
    uint16_t peer_port;
    uint32_t peer_ip;       /* network byte order */
    uint8_t  peer_ip6[16];
    char     unix_path[108];
    size_t   unix_path_len;
    char     peer_unix_path[108];
    size_t   peer_unix_len;

    /* Peer for connected stream / seqpacket / unix socketpair sockets */
    struct ksocket *peer;
    /* Pending incoming connection queue for listening sockets (lazily allocated in listen) */
    struct ksocket **accept_q;
    int              accept_cnt;

    /* Receive ring buffer (lazily allocated, power-of-2 capacity) */
    uint8_t       *rx_buf;
    size_t         rx_cap;
    size_t         rx_head;
    size_t         rx_tail;
    size_t         rx_cnt;
    bool           rx_grow_capped;

    /* SMP unlocked bulk-copy pinning & disjoint ring reservations */
    uint32_t       io_in_flight;
    size_t         rx_reserved_wr;
    size_t         rx_reserved_rd;
    uint32_t       rx_wr_waiters;
    uint32_t       rx_rd_waiters;
    bool           defer_free;

    /* CoW page-loan zero-copy queue for SOCK_STREAM (always strictly precedes rx_buf!) */
    paddr_t       *zc_pages;
    size_t         zc_head;
    size_t         zc_tail;
    size_t         zc_cnt;
    size_t         zc_head_off;
    uint8_t        zc_dirty_streak;
    bool           zc_disabled;

    /* Datagram metadata queue (lazily allocated for DGRAM/SEQPACKET/NETLINK) */
    kdgram_meta_t *dg_q;
    int            dg_head;
    int            dg_tail;
    int            dg_cnt;

    /* CoW page-loan zero-copy ring for SOCK_DGRAM interior pages */
    paddr_t       *dg_zc_pool;
    size_t         dg_zc_head;
    size_t         dg_zc_tail;
    size_t         dg_zc_cnt;
    uint8_t        dg_zc_dirty_streak;
    bool           dg_zc_disabled;

    /* Generation-validated O(1) UDP destination lookup cache */
    struct ksocket *udp_cache_dst;
    uint64_t        udp_cache_gen;
    uint16_t        udp_cache_port;
    int             udp_cache_domain;
    bool            udp_cache_v4;
};

static ksocket_t *g_socks[MAX_SOCKETS];
static int        g_max_sock_slot = -1;
static uint64_t   g_udp_table_gen = 1;
static uint16_t   g_ephemeral_port = 32768;

static inline bool sock_is_dgram_mode(const ksocket_t *s) {
    return s->type == SOCK_DGRAM || s->type == SOCK_RAW ||
           s->type == SOCK_SEQPACKET || s->domain == AF_NETLINK;
}

static inline size_t sock_stream_max_cap(const ksocket_t *s) {
    return (s && s->domain == AF_UNIX) ? SOCK_UNIX_STREAM_BUF_CAP : SOCK_STREAM_BUF_CAP;
}

static inline size_t sock_zc_bytes(const ksocket_t *s) {
    return (s->zc_cnt == 0) ? 0 : (s->zc_cnt * PAGE_SIZE - s->zc_head_off);
}

static inline size_t sock_stream_total_bytes(const ksocket_t *s) {
    return sock_zc_bytes(s) + s->rx_cnt;
}

static void sock_zc_release_all(ksocket_t *s) {
    if (!s) return;
    if (s->zc_pages) {
        while (s->zc_cnt > 0) {
            pmm_ref_dec(s->zc_pages[s->zc_head]);
            s->zc_head = (s->zc_head + 1U) & SOCK_ZC_MASK;
            s->zc_cnt--;
        }
        kfree(s->zc_pages);
        s->zc_pages = NULL;
    }
    s->zc_head = 0;
    s->zc_tail = 0;
    s->zc_cnt = 0;
    s->zc_head_off = 0;
    if (s->dg_zc_pool) {
        while (s->dg_zc_cnt > 0) {
            pmm_ref_dec(s->dg_zc_pool[s->dg_zc_head]);
            s->dg_zc_head = (s->dg_zc_head + 1U) & DG_ZC_POOL_MASK;
            s->dg_zc_cnt--;
        }
        kfree(s->dg_zc_pool);
        s->dg_zc_pool = NULL;
    }
    s->dg_zc_head = 0;
    s->dg_zc_tail = 0;
    s->dg_zc_cnt = 0;
}

static inline size_t sock_dgram_max_cap(const ksocket_t *s) {
    return (s && s->domain == AF_UNIX) ? SOCK_UNIX_DGRAM_BUF_CAP : SOCK_DGRAM_BUF_CAP;
}

static inline uint32_t ip4_loopback_be(void) {
    uint8_t b[4] = { 127, 0, 0, 1 };
    uint32_t v;
    memcpy(&v, b, 4);
    return v;
}

static void ip6_set_loopback(uint8_t out[16]) {
    memset(out, 0, 16);
    out[15] = 1;
}

static void ip6_set_v4mapped(uint8_t out[16], uint32_t ip4_be) {
    memset(out, 0, 16);
    out[10] = 0xFF;
    out[11] = 0xFF;
    if (ip4_be == 0) ip4_be = ip4_loopback_be();
    memcpy(out + 12, &ip4_be, 4);
}

static bool ip6_is_zero(const uint8_t a[16]) {
    for (int i = 0; i < 16; i++) {
        if (a[i] != 0) return false;
    }
    return true;
}

static bool ip6_is_loopback(const uint8_t a[16]) {
    for (int i = 0; i < 15; i++) {
        if (a[i] != 0) return false;
    }
    return a[15] == 1;
}

static bool ip6_is_v4mapped(const uint8_t a[16], uint32_t *out_ip4) {
    for (int i = 0; i < 10; i++) {
        if (a[i] != 0) return false;
    }
    if (a[10] != 0xFF || a[11] != 0xFF) return false;
    if (out_ip4) memcpy(out_ip4, a + 12, 4);
    return true;
}

static inline bool sock_can_unlock_uaccess(size_t len, size_t min_len) {
    if (g_smp_online_cpus <= 1U || len < min_len) return false;
    if (g_rt_timer_earliest_ns != 0) return false;
    proc_t *p = proc_current();
    return p && p->mm && p->mm->refcount == 1U && klock_is_held();
}

static inline bool sock_uaddr_valid(uint64_t uaddr, size_t len) {
    return uaddr >= PAGE_SIZE && uaddr < USER_VA_MAX && len <= USER_VA_MAX - uaddr;
}

static void sock_io_done(ksocket_t *s) {
    if (s->io_in_flight > 0) s->io_in_flight--;
    if (s->io_in_flight == 0 && s->defer_free) {
        sock_zc_release_all(s);
        if (s->rx_buf) { kfree(s->rx_buf); s->rx_buf = NULL; }
        if (s->dg_q)   { kfree(s->dg_q);   s->dg_q = NULL; }
        kfree(s);
    }
}

static int sock_grow_stream_rx(ksocket_t *s) {
    if (!s || sock_is_dgram_mode(s) || s->rx_grow_capped) return 0;
    if (s->io_in_flight > 0) return -EBUSY;
    size_t max_cap = sock_stream_max_cap(s);
    if (s->rx_cap >= max_cap) return 0;
    size_t target = max_cap;
    uint8_t *nbuf = (uint8_t *)kmalloc(target);
    if (!nbuf && target > 1048576U && s->rx_cap < 1048576U) {
        target = 1048576U;
        nbuf = (uint8_t *)kmalloc(target);
    }
    if (!nbuf && target > 262144U && s->rx_cap < 262144U) {
        target = 262144U;
        nbuf = (uint8_t *)kmalloc(target);
    }
    if (!nbuf && target > 65536U && s->rx_cap < 65536U) {
        target = 65536U;
        nbuf = (uint8_t *)kmalloc(target);
    }
    if (!nbuf) {
        s->rx_grow_capped = true;
        return -ENOMEM;
    }
    if (s->rx_buf && s->rx_cnt > 0) {
        size_t first = MIN(s->rx_cnt, s->rx_cap - s->rx_head);
        memcpy(nbuf, s->rx_buf + s->rx_head, first);
        if (s->rx_cnt > first) {
            memcpy(nbuf + first, s->rx_buf, s->rx_cnt - first);
        }
    }
    if (s->rx_buf) kfree(s->rx_buf);
    s->rx_buf = nbuf;
    s->rx_cap = target;
    s->rx_head = 0;
    s->rx_tail = s->rx_cnt;
    if (target < max_cap) s->rx_grow_capped = true;
    return 0;
}

static int sock_ensure_rx_for(ksocket_t *s, size_t hint_len) {
    if (!s) return -EBADF;
    if (!s->rx_buf) {
        size_t cap;
        size_t max_cap;
        if (sock_is_dgram_mode(s)) {
            max_cap = sock_dgram_max_cap(s);
            cap = max_cap;
        } else {
            max_cap = sock_stream_max_cap(s);
            cap = (hint_len <= SOCK_STREAM_SMALL_CAP) ? SOCK_STREAM_SMALL_CAP : max_cap;
        }
        size_t want_cap = cap;
        s->rx_buf = (uint8_t *)kmalloc(cap);
        if (!s->rx_buf && cap > 1048576U) {
            cap = 1048576U;
            s->rx_buf = (uint8_t *)kmalloc(cap);
        }
        if (!s->rx_buf && cap > 262144U) {
            cap = 262144U;
            s->rx_buf = (uint8_t *)kmalloc(cap);
        }
        if (!s->rx_buf && cap > 65536U && !sock_is_dgram_mode(s)) {
            cap = 65536U;
            s->rx_buf = (uint8_t *)kmalloc(cap);
        }
        if (!s->rx_buf && cap > SOCK_STREAM_SMALL_CAP && !sock_is_dgram_mode(s)) {
            cap = SOCK_STREAM_SMALL_CAP;
            s->rx_buf = (uint8_t *)kmalloc(cap);
        }
        if (!s->rx_buf) return -ENOMEM;
        s->rx_cap = cap;
        s->rx_head = 0;
        s->rx_tail = 0;
        s->rx_cnt = 0;
        if (!sock_is_dgram_mode(s) && cap < want_cap) {
            s->rx_grow_capped = true;
        }
    } else if (!sock_is_dgram_mode(s) && !s->rx_grow_capped &&
               s->rx_cap < sock_stream_max_cap(s) &&
               hint_len > s->rx_cap - s->rx_cnt) {
        (void)sock_grow_stream_rx(s);
    }
    if (sock_is_dgram_mode(s) && !s->dg_q) {
        s->dg_q = (kdgram_meta_t *)kzalloc(sizeof(kdgram_meta_t) * DGRAM_Q_CAP);
        if (!s->dg_q) return -ENOMEM;
        s->dg_head = 0;
        s->dg_tail = 0;
        s->dg_cnt = 0;
    }
    return 0;
}

static int sock_ensure_rx(ksocket_t *s) {
    return sock_ensure_rx_for(s, sock_stream_max_cap(s));
}

static uint16_t alloc_ephemeral_port(int type) {
    for (int tries = 0; tries < 28232; tries++) {
        uint16_t cand = g_ephemeral_port++;
        if (g_ephemeral_port < 32768 || g_ephemeral_port > 60999) {
            g_ephemeral_port = 32768;
        }
        bool used = false;
        for (int i = 0; i <= g_max_sock_slot; i++) {
            ksocket_t *c = g_socks[i];
            if (c && !c->closed && c->bound && c->type == type &&
                (c->domain == AF_INET || c->domain == AF_INET6) &&
                c->local_port == cand) {
                used = true;
                break;
            }
        }
        if (!used) return cand;
    }
    return g_ephemeral_port++;
}

static void sock_autobind_inet(ksocket_t *s) {
    if (!s || s->local_port != 0) return;
    if (s->domain != AF_INET && s->domain != AF_INET6) return;
    s->local_port = alloc_ephemeral_port(s->type);
    if (s->domain == AF_INET) {
        if (s->local_ip == 0) s->local_ip = ip4_loopback_be();
        s->local_is_v4 = true;
    } else {
        if (ip6_is_zero(s->local_ip6)) {
            if (s->peer_is_v4) ip6_set_v4mapped(s->local_ip6, ip4_loopback_be());
            else ip6_set_loopback(s->local_ip6);
        }
    }
    s->bound = true;
    if (s->type == SOCK_DGRAM) g_udp_table_gen++;
}

static ksocket_t *sock_alloc(int domain, int type, int protocol, bool nonblock) {
    int slot = -1;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!g_socks[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return NULL;
    ksocket_t *s = (ksocket_t *)kzalloc(sizeof(ksocket_t));
    if (!s) return NULL;
    s->slot = slot;
    s->domain = domain;
    s->type = type & 0xF;
    s->protocol = protocol;
    s->nonblock = nonblock;
    s->v6only = false; /* Linux default: dual-stack enabled */
    s->sndbuf = 262144;
    s->rcvbuf = 262144;
    s->tcp_maxseg = 32768; /* Linux loopback MSS (MTU 65536) */
    s->ipv6_checksum = -1;
    proc_t *cur = proc_current();
    if (cur) {
        s->cred_pid = cur->tgid;
        s->listener_pid = cur->pid;
        s->cred_uid = cur->euid;
        s->cred_gid = cur->egid;
    }
    g_socks[slot] = s;
    if (slot > g_max_sock_slot) g_max_sock_slot = slot;
    return s;
}

/* Format an INET/INET6/UNIX address for getsockname, getpeername, accept, recvfrom */
static uint32_t format_inet_addr(int domain, uint16_t port, uint32_t ip4_be,
                                 const uint8_t ip6[16], bool is_v4, bool prefer_loopback,
                                 uint8_t out_sa[112]) {
    memset(out_sa, 0, 112);
    if (domain == AF_INET) {
        *(uint16_t *)out_sa = (uint16_t)AF_INET;
        out_sa[2] = (uint8_t)(port >> 8);
        out_sa[3] = (uint8_t)(port & 0xFF);
        uint32_t ip = ip4_be;
        if (ip == 0 && prefer_loopback) ip = ip4_loopback_be();
        memcpy(out_sa + 4, &ip, 4);
        return 16;
    }
    if (domain == AF_INET6) {
        *(uint16_t *)out_sa = (uint16_t)AF_INET6;
        out_sa[2] = (uint8_t)(port >> 8);
        out_sa[3] = (uint8_t)(port & 0xFF);
        if (ip6 && !ip6_is_zero(ip6)) {
            memcpy(out_sa + 8, ip6, 16);
        } else if (is_v4) {
            ip6_set_v4mapped(out_sa + 8, ip4_be ? ip4_be : ip4_loopback_be());
        } else if (prefer_loopback) {
            ip6_set_loopback(out_sa + 8);
        }
        return 28;
    }
    return 0;
}

static bool domains_compat_inet(const ksocket_t *cand, int req_domain, bool req_is_v4) {
    if (cand->domain == req_domain) return true;
    if (cand->domain == AF_INET6 && req_domain == AF_INET) {
        return !cand->v6only;
    }
    if (cand->domain == AF_INET && req_domain == AF_INET6) {
        return req_is_v4;
    }
    return false;
}

/* 4-tuple first, wildcard second UDP demux (matches Linux udp4/6_lib_lookup) */
static ksocket_t *udp_lookup_dst(ksocket_t *src, int dst_domain,
                                 uint16_t dst_port, bool dst_is_v4) {
    if (dst_port == 0) return NULL;
    if (src && src->udp_cache_gen == g_udp_table_gen &&
        src->udp_cache_port == dst_port &&
        src->udp_cache_domain == dst_domain &&
        src->udp_cache_v4 == dst_is_v4) {
        return src->udp_cache_dst;
    }
    ksocket_t *wildcard_cand = NULL;
    ksocket_t *any_cand = NULL;
    ksocket_t *res = NULL;
    for (int i = 0; i <= g_max_sock_slot; i++) {
        ksocket_t *c = g_socks[i];
        if (!c || c->closed || c->type != SOCK_DGRAM || !c->bound) continue;
        if (c->local_port != dst_port) continue;
        if (!domains_compat_inet(c, dst_domain, dst_is_v4)) continue;
        if (c->connected && src && src->local_port != 0 && c->peer_port == src->local_port) {
            res = c; /* Exact 4-tuple match (essential for iperf3 -u -P N!) */
            break;
        }
        if (!c->connected && !wildcard_cand) {
            wildcard_cand = c;
        }
        if (!any_cand) any_cand = c;
    }
    if (!res) res = wildcard_cand ? wildcard_cand : any_cand;
    if (src) {
        src->udp_cache_dst = res;
        src->udp_cache_gen = g_udp_table_gen;
        src->udp_cache_port = dst_port;
        src->udp_cache_domain = dst_domain;
        src->udp_cache_v4 = dst_is_v4;
    }
    return res;
}

static ksocket_t *unix_lookup_bound(int type, bool need_listen,
                                    const char *path, size_t plen,
                                    const char *norm) {
    for (int i = 0; i <= g_max_sock_slot; i++) {
        ksocket_t *c = g_socks[i];
        if (!c || c->closed || c->domain != AF_UNIX || !c->bound) continue;
        if (c->type != type) continue;
        if (need_listen && !c->listening) continue;
        if (plen > 0 && path[0] == '\0') {
            if (c->unix_path_len == plen && memcmp(c->unix_path, path, plen) == 0) {
                return c;
            }
        } else if (c->unix_path_len > 0 && c->unix_path[0] != '\0') {
            if ((norm && strcmp(c->unix_path, norm) == 0) ||
                strcmp(c->unix_path, path) == 0) {
                return c;
            }
        }
    }
    return NULL;
}

static int ring_copy_in(ksocket_t *dst, bool from_user, uint64_t src_ptr, size_t len) {
    if (len == 0) return 0;
    size_t first = MIN(len, dst->rx_cap - dst->rx_tail);
    if (from_user) {
        if (copy_from_user(dst->rx_buf + dst->rx_tail, (vaddr_t)src_ptr, first) < 0) return -EFAULT;
        if (len > first) {
            if (copy_from_user(dst->rx_buf, (vaddr_t)(src_ptr + first), len - first) < 0) return -EFAULT;
        }
    } else {
        const uint8_t *p = (const uint8_t *)(uintptr_t)src_ptr;
        memcpy(dst->rx_buf + dst->rx_tail, p, first);
        if (len > first) {
            memcpy(dst->rx_buf, p + first, len - first);
        }
    }
    dst->rx_tail = (dst->rx_tail + len) & (dst->rx_cap - 1);
    dst->rx_cnt += len;
    return 0;
}

static int ring_copy_out(ksocket_t *s, size_t offset, bool to_user, uint64_t dst_ptr, size_t len) {
    if (len == 0) return 0;
    size_t first = MIN(len, s->rx_cap - offset);
    if (to_user) {
        if (copy_to_user((vaddr_t)dst_ptr, s->rx_buf + offset, first) < 0) return -EFAULT;
        if (len > first) {
            if (copy_to_user((vaddr_t)(dst_ptr + first), s->rx_buf, len - first) < 0) return -EFAULT;
        }
    } else {
        uint8_t *p = (uint8_t *)(uintptr_t)dst_ptr;
        memcpy(p, s->rx_buf + offset, first);
        if (len > first) {
            memcpy(p + first, s->rx_buf, len - first);
        }
    }
    return 0;
}

static __attribute__((noinline)) int sock_ring_write_smp_unlocked(
    ksocket_t *dst, const ksocket_t *src_stream, uint64_t ptr, size_t len) {
    if (!sock_uaddr_valid(ptr, len)) return -EFAULT;
    uint8_t *rbuf = dst->rx_buf;
    size_t rcap = dst->rx_cap;
    size_t tail = dst->rx_tail;
    size_t first = MIN(len, rcap - tail);
    dst->rx_reserved_wr = len;
    dst->io_in_flight++;
    klock_release();
    int urc = arch_uaccess_copy(rbuf + tail, (const void *)(uintptr_t)ptr, first);
    if (urc == 0 && len > first) {
        urc = arch_uaccess_copy(rbuf, (const void *)(uintptr_t)(ptr + first), len - first);
    }
    klock_acquire();
    dst->rx_reserved_wr = 0;
    if (dst->rx_wr_waiters > 0) sched_wake(&dst->rx_reserved_wr);
    bool gone = dst->closed || dst->defer_free;
    if (src_stream) {
        gone = gone || dst->shut_rd || src_stream->closed || src_stream->shut_wr ||
               src_stream->peer_closed || src_stream->peer != dst;
    }
    if (gone) {
        sock_io_done(dst);
        return -EPIPE;
    }
    if (urc < 0) {
        sock_io_done(dst);
        return -EFAULT;
    }
    dst->rx_tail = (dst->rx_tail + len) & (dst->rx_cap - 1);
    dst->rx_cnt += len;
    sock_io_done(dst);
    return 0;
}

static __attribute__((noinline)) int sock_ring_read_smp_unlocked(
    ksocket_t *s, size_t start_off, size_t reserve_bytes,
    uint64_t ptr, size_t cpy, bool *out_gone) {
    *out_gone = false;
    if (!sock_uaddr_valid(ptr, cpy)) return -EFAULT;
    uint8_t *rbuf = s->rx_buf;
    size_t rcap = s->rx_cap;
    size_t first = MIN(cpy, rcap - start_off);
    s->rx_reserved_rd = reserve_bytes;
    s->io_in_flight++;
    klock_release();
    int urc = arch_uaccess_copy((void *)(uintptr_t)ptr, rbuf + start_off, first);
    if (urc == 0 && cpy > first) {
        urc = arch_uaccess_copy((void *)(uintptr_t)(ptr + first), rbuf, cpy - first);
    }
    klock_acquire();
    s->rx_reserved_rd = 0;
    if (s->rx_rd_waiters > 0) sched_wake(&s->rx_reserved_rd);
    *out_gone = s->closed || s->defer_free;
    sock_io_done(s);
    return urc < 0 ? -EFAULT : 0;
}

static __attribute__((noinline)) ssize_t dgram_enqueue_smp(ksocket_t *dst, const ksocket_t *src,
                             bool from_user, uint64_t ptr, size_t len,
                             bool block_if_full, bool nonblock) {
    if (!dst || dst->closed) return -ECONNREFUSED;
    int rc = sock_ensure_rx(dst);
    if (rc < 0) return rc;
    if (len > dst->rx_cap) return -EMSGSIZE;

    while (dst->rx_reserved_wr != 0) {
        if (dst->closed || dst->defer_free) return block_if_full ? -EPIPE : (ssize_t)len;
        if (nonblock && block_if_full) return -EAGAIN;
        if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        dst->rx_wr_waiters++;
        dst->io_in_flight++;
        sched_sleep(&dst->rx_reserved_wr, 100000ULL);
        dst->rx_wr_waiters--;
        bool gone = dst->closed || dst->defer_free;
        sock_io_done(dst);
        if (gone) return block_if_full ? -EPIPE : (ssize_t)len;
    }

    /* Check if this INET/INET6 UDP datagram qualifies for head-copy + interior CoW page-loan ZC */
    bool zc_cand = false;
    size_t zc_hlen = 0, zc_npages = 0, zc_tlen = 0;
    if (from_user && dst->type == SOCK_DGRAM &&
        (dst->domain == AF_INET || dst->domain == AF_INET6) &&
        !dst->dg_zc_disabled && len >= 2 * PAGE_SIZE && g_current && g_current->mm) {
        size_t page_off = (size_t)(ptr & (PAGE_SIZE - 1));
        size_t hlen = (page_off == 0) ? PAGE_SIZE : (PAGE_SIZE - page_off);
        if (hlen >= 256 && len > hlen) {
            size_t rem = len - hlen;
            size_t np = rem >> PAGE_SHIFT;
            size_t tl = rem & (PAGE_SIZE - 1);
            if (np >= 1 && np <= 16) {
                zc_cand = true;
                zc_hlen = hlen;
                zc_npages = np;
                zc_tlen = tl;
            }
        }
    }
    size_t rx_need = zc_cand ? (zc_hlen + zc_tlen) : len;

    if (block_if_full) {
        while (dst->dg_cnt >= DGRAM_Q_CAP ||
               dst->rx_cnt + dst->rx_reserved_wr + rx_need > dst->rx_cap ||
               dst->rx_reserved_wr != 0 ||
               (zc_cand && dst->dg_zc_cnt + zc_npages > DG_ZC_POOL_CAP)) {
            if (dst->closed || dst->defer_free) return -EPIPE;
            if (nonblock) return -EAGAIN;
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_wake_kick(dst);
            dst->io_in_flight++;
            sched_sleep(src ? (void *)src : (void *)dst, 1000000ULL);
            bool gone = dst->closed || dst->defer_free;
            sock_io_done(dst);
            if (gone) return -EPIPE;
        }
    } else if (dst->dg_cnt >= DGRAM_Q_CAP ||
               dst->rx_cnt + dst->rx_reserved_wr + rx_need > dst->rx_cap ||
               (zc_cand && dst->dg_zc_cnt + zc_npages > DG_ZC_POOL_CAP)) {
        /* Give receiver a turn to drain, then drop cleanly like Linux loopback UDP */
        sched_wake_kick(dst);
        dst->io_in_flight++;
        sched_yield();
        bool gone = dst->closed || dst->defer_free;
        sock_io_done(dst);
        if (gone || dst->dg_cnt >= DGRAM_Q_CAP ||
            dst->rx_cnt + dst->rx_reserved_wr + rx_need > dst->rx_cap ||
            dst->rx_reserved_wr != 0 ||
            (zc_cand && dst->dg_zc_cnt + zc_npages > DG_ZC_POOL_CAP)) {
            return (ssize_t)len;
        }
    }

    if (dst->dg_cnt == 0 && dst->rx_reserved_wr == 0 && dst->rx_reserved_rd == 0) {
        dst->dg_head = 0;
        dst->dg_tail = 0;
        dst->rx_head = 0;
        dst->rx_tail = 0;
        dst->rx_cnt  = 0;
        dst->dg_zc_head = 0;
        dst->dg_zc_tail = 0;
        dst->dg_zc_cnt  = 0;
    }

    uint32_t off = (uint32_t)dst->rx_tail;
    uint32_t meta_rx_bytes = (uint32_t)len;
    uint16_t meta_head_len = 0;
    uint16_t meta_zc_npages = 0;
    uint32_t meta_zc_idx = 0;
    bool used_zc = false;

    if (zc_cand) {
        if (!dst->dg_zc_pool) {
            dst->dg_zc_pool = (paddr_t *)kmalloc(DG_ZC_POOL_CAP * sizeof(paddr_t));
        }
        if (dst->dg_zc_pool) {
            paddr_t pas[16];
            bool src_mod = false;
            size_t got = mm_loan_pages(g_current->mm, (vaddr_t)(ptr + zc_hlen),
                                       zc_npages, pas, &src_mod);
            if (src_mod) {
                if (++dst->dg_zc_dirty_streak >= 4) dst->dg_zc_disabled = true;
            } else if (got == zc_npages) {
                dst->dg_zc_dirty_streak = 0;
            }
            if (got == zc_npages) {
                size_t saved_tail = dst->rx_tail;
                size_t saved_cnt  = dst->rx_cnt;
                int c1 = ring_copy_in(dst, true, ptr, zc_hlen);
                int c2 = (c1 == 0 && zc_tlen > 0)
                         ? ring_copy_in(dst, true, ptr + zc_hlen + (zc_npages << PAGE_SHIFT), zc_tlen)
                         : 0;
                if (c1 < 0 || c2 < 0) {
                    dst->rx_tail = saved_tail;
                    dst->rx_cnt  = saved_cnt;
                    for (size_t i = 0; i < got; i++) pmm_ref_dec(pas[i]);
                    return -EFAULT;
                }
                meta_zc_idx = (uint32_t)dst->dg_zc_tail;
                for (size_t i = 0; i < zc_npages; i++) {
                    dst->dg_zc_pool[dst->dg_zc_tail] = pas[i];
                    dst->dg_zc_tail = (dst->dg_zc_tail + 1U) & DG_ZC_POOL_MASK;
                }
                dst->dg_zc_cnt += zc_npages;
                meta_rx_bytes = (uint32_t)(zc_hlen + zc_tlen);
                meta_head_len = (uint16_t)zc_hlen;
                meta_zc_npages = (uint16_t)zc_npages;
                used_zc = true;
            }
        }
    }

    if (!used_zc) {
        if (dst->rx_cnt + dst->rx_reserved_wr + len > dst->rx_cap) {
            if (!block_if_full) {
                sched_wake_kick(dst);
                dst->io_in_flight++;
                sched_yield();
                bool gone = dst->closed || dst->defer_free;
                sock_io_done(dst);
                if (gone || dst->dg_cnt >= DGRAM_Q_CAP ||
                    dst->rx_cnt + dst->rx_reserved_wr + len > dst->rx_cap ||
                    dst->rx_reserved_wr != 0) {
                    return (ssize_t)len;
                }
            } else {
                while (dst->dg_cnt >= DGRAM_Q_CAP ||
                       dst->rx_cnt + dst->rx_reserved_wr + len > dst->rx_cap ||
                       dst->rx_reserved_wr != 0) {
                    if (dst->closed || dst->defer_free) return -EPIPE;
                    if (nonblock) return -EAGAIN;
                    if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
                    sched_wake_kick(dst);
                    dst->io_in_flight++;
                    sched_sleep(src ? (void *)src : (void *)dst, 1000000ULL);
                    bool gone = dst->closed || dst->defer_free;
                    sock_io_done(dst);
                    if (gone) return -EPIPE;
                }
            }
            if (dst->dg_cnt == 0 && dst->rx_reserved_wr == 0 && dst->rx_reserved_rd == 0) {
                dst->dg_head = 0;
                dst->dg_tail = 0;
                dst->rx_head = 0;
                dst->rx_tail = 0;
                dst->rx_cnt  = 0;
                dst->dg_zc_head = 0;
                dst->dg_zc_tail = 0;
                dst->dg_zc_cnt  = 0;
            }
            off = (uint32_t)dst->rx_tail;
        }
        if (from_user && sock_can_unlock_uaccess(len, 512U)) {
            int urc = sock_ring_write_smp_unlocked(dst, NULL, ptr, len);
            if (urc == -EPIPE) return block_if_full ? -EPIPE : (ssize_t)len;
            if (urc < 0) return urc;
        } else {
            if (ring_copy_in(dst, from_user, ptr, len) < 0) return -EFAULT;
        }
    }

    kdgram_meta_t *m = &dst->dg_q[dst->dg_tail];
    m->offset = off;
    m->len = (uint32_t)len;
    m->rx_bytes = meta_rx_bytes;
    m->zc_idx = meta_zc_idx;
    m->head_len = meta_head_len;
    m->zc_npages = meta_zc_npages;
    if (src) {
        m->src_domain = src->domain;
        m->src_port = src->local_port;
        m->src_is_v4 = (src->domain == AF_INET) || src->local_is_v4;
        m->src_ip = src->local_ip ? src->local_ip : ip4_loopback_be();
        if (src->domain == AF_INET6) {
            memcpy(m->src_ip6, src->local_ip6, 16);
        } else if (dst->domain == AF_INET6) {
            memset(m->src_ip6, 0, 16);
        }
        if (src->domain == AF_UNIX) {
            if (src->bound && src->unix_path_len > 0) {
                size_t pl = MIN(src->unix_path_len, sizeof(m->src_unix_path));
                memcpy(m->src_unix_path, src->unix_path, pl);
                m->src_unix_len = (uint16_t)pl;
            } else {
                m->src_unix_len = 0;
            }
        }
    } else {
        m->src_domain = 0;
        m->src_port = 0;
        m->src_is_v4 = false;
        m->src_ip = 0;
        m->src_unix_len = 0;
        if (dst->domain == AF_INET6) {
            memset(m->src_ip6, 0, 16);
        }
    }
    dst->dg_tail = (dst->dg_tail + 1) & (DGRAM_Q_CAP - 1);
    dst->dg_cnt++;
    if (len >= 512U) sched_wake_kick(dst);
    else sched_wake(dst);
    return (ssize_t)len;
}

static ssize_t dgram_enqueue(ksocket_t *dst, const ksocket_t *src,
                             bool from_user, uint64_t ptr, size_t len,
                             bool block_if_full, bool nonblock) {
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        return dgram_enqueue_smp(dst, src, from_user, ptr, len, block_if_full, nonblock);
    }
    if (!dst || dst->closed) return -ECONNREFUSED;
    int rc = sock_ensure_rx(dst);
    if (rc < 0) return rc;
    if (len > dst->rx_cap) return -EMSGSIZE;

    /* Check if this INET/INET6 UDP datagram qualifies for head-copy + interior CoW page-loan ZC */
    bool zc_cand = false;
    size_t zc_hlen = 0, zc_npages = 0, zc_tlen = 0;
    if (from_user && dst->type == SOCK_DGRAM &&
        (dst->domain == AF_INET || dst->domain == AF_INET6) &&
        !dst->dg_zc_disabled && len >= 2 * PAGE_SIZE && g_current && g_current->mm) {
        size_t page_off = (size_t)(ptr & (PAGE_SIZE - 1));
        size_t hlen = (page_off == 0) ? PAGE_SIZE : (PAGE_SIZE - page_off);
        if (hlen >= 256 && len > hlen) {
            size_t rem = len - hlen;
            size_t np = rem >> PAGE_SHIFT;
            size_t tl = rem & (PAGE_SIZE - 1);
            if (np >= 1 && np <= 16) {
                zc_cand = true;
                zc_hlen = hlen;
                zc_npages = np;
                zc_tlen = tl;
            }
        }
    }
    size_t rx_need = zc_cand ? (zc_hlen + zc_tlen) : len;

    if (block_if_full) {
        while (dst->dg_cnt >= DGRAM_Q_CAP || dst->rx_cnt + rx_need > dst->rx_cap ||
               (zc_cand && dst->dg_zc_cnt + zc_npages > DG_ZC_POOL_CAP)) {
            if (dst->closed) return -EPIPE;
            if (nonblock) return -EAGAIN;
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_wake(dst);
            sched_sleep(src ? (void *)src : (void *)dst, 1000000ULL);
        }
    } else if (dst->dg_cnt >= DGRAM_Q_CAP || dst->rx_cnt + rx_need > dst->rx_cap ||
               (zc_cand && dst->dg_zc_cnt + zc_npages > DG_ZC_POOL_CAP)) {
        /* Give single-CPU receiver a turn to drain, then drop cleanly like Linux loopback UDP */
        sched_wake(dst);
        sched_yield();
        if (dst->closed || dst->dg_cnt >= DGRAM_Q_CAP || dst->rx_cnt + rx_need > dst->rx_cap ||
            (zc_cand && dst->dg_zc_cnt + zc_npages > DG_ZC_POOL_CAP)) {
            return (ssize_t)len;
        }
    }

    if (dst->dg_cnt == 0) {
        dst->dg_head = 0;
        dst->dg_tail = 0;
        dst->rx_head = 0;
        dst->rx_tail = 0;
        dst->rx_cnt  = 0;
        dst->dg_zc_head = 0;
        dst->dg_zc_tail = 0;
        dst->dg_zc_cnt  = 0;
    }

    uint32_t off = (uint32_t)dst->rx_tail;
    uint32_t meta_rx_bytes = (uint32_t)len;
    uint16_t meta_head_len = 0;
    uint16_t meta_zc_npages = 0;
    uint32_t meta_zc_idx = 0;
    bool used_zc = false;

    if (zc_cand) {
        if (!dst->dg_zc_pool) {
            dst->dg_zc_pool = (paddr_t *)kmalloc(DG_ZC_POOL_CAP * sizeof(paddr_t));
        }
        if (dst->dg_zc_pool) {
            paddr_t pas[16];
            bool src_mod = false;
            size_t got = mm_loan_pages(g_current->mm, (vaddr_t)(ptr + zc_hlen),
                                       zc_npages, pas, &src_mod);
            if (src_mod) {
                if (++dst->dg_zc_dirty_streak >= 4) dst->dg_zc_disabled = true;
            } else if (got == zc_npages) {
                dst->dg_zc_dirty_streak = 0;
            }
            if (got == zc_npages) {
                size_t saved_tail = dst->rx_tail;
                size_t saved_cnt  = dst->rx_cnt;
                int c1 = ring_copy_in(dst, true, ptr, zc_hlen);
                int c2 = (c1 == 0 && zc_tlen > 0)
                         ? ring_copy_in(dst, true, ptr + zc_hlen + (zc_npages << PAGE_SHIFT), zc_tlen)
                         : 0;
                if (c1 < 0 || c2 < 0) {
                    dst->rx_tail = saved_tail;
                    dst->rx_cnt  = saved_cnt;
                    for (size_t i = 0; i < got; i++) pmm_ref_dec(pas[i]);
                    return -EFAULT;
                }
                meta_zc_idx = (uint32_t)dst->dg_zc_tail;
                for (size_t i = 0; i < zc_npages; i++) {
                    dst->dg_zc_pool[dst->dg_zc_tail] = pas[i];
                    dst->dg_zc_tail = (dst->dg_zc_tail + 1U) & DG_ZC_POOL_MASK;
                }
                dst->dg_zc_cnt += zc_npages;
                meta_rx_bytes = (uint32_t)(zc_hlen + zc_tlen);
                meta_head_len = (uint16_t)zc_hlen;
                meta_zc_npages = (uint16_t)zc_npages;
                used_zc = true;
            }
        }
    }

    if (!used_zc) {
        if (dst->rx_cnt + len > dst->rx_cap) {
            if (!block_if_full) {
                sched_wake(dst);
                sched_yield();
                if (dst->closed || dst->dg_cnt >= DGRAM_Q_CAP || dst->rx_cnt + len > dst->rx_cap) {
                    return (ssize_t)len;
                }
            } else {
                while (dst->dg_cnt >= DGRAM_Q_CAP || dst->rx_cnt + len > dst->rx_cap) {
                    if (dst->closed) return -EPIPE;
                    if (nonblock) return -EAGAIN;
                    if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
                    sched_wake(dst);
                    sched_sleep(src ? (void *)src : (void *)dst, 1000000ULL);
                }
            }
            if (dst->dg_cnt == 0) {
                dst->dg_head = 0;
                dst->dg_tail = 0;
                dst->rx_head = 0;
                dst->rx_tail = 0;
                dst->rx_cnt  = 0;
                dst->dg_zc_head = 0;
                dst->dg_zc_tail = 0;
                dst->dg_zc_cnt  = 0;
            }
            off = (uint32_t)dst->rx_tail;
        }
        if (ring_copy_in(dst, from_user, ptr, len) < 0) return -EFAULT;
    }

    kdgram_meta_t *m = &dst->dg_q[dst->dg_tail];
    m->offset = off;
    m->len = (uint32_t)len;
    m->rx_bytes = meta_rx_bytes;
    m->zc_idx = meta_zc_idx;
    m->head_len = meta_head_len;
    m->zc_npages = meta_zc_npages;
    if (src) {
        m->src_domain = src->domain;
        m->src_port = src->local_port;
        m->src_is_v4 = (src->domain == AF_INET) || src->local_is_v4;
        m->src_ip = src->local_ip ? src->local_ip : ip4_loopback_be();
        if (src->domain == AF_INET6) {
            memcpy(m->src_ip6, src->local_ip6, 16);
        } else if (dst->domain == AF_INET6) {
            memset(m->src_ip6, 0, 16);
        }
        if (src->domain == AF_UNIX) {
            if (src->bound && src->unix_path_len > 0) {
                size_t pl = MIN(src->unix_path_len, sizeof(m->src_unix_path));
                memcpy(m->src_unix_path, src->unix_path, pl);
                m->src_unix_len = (uint16_t)pl;
            } else {
                m->src_unix_len = 0;
            }
        }
    } else {
        m->src_domain = 0;
        m->src_port = 0;
        m->src_is_v4 = false;
        m->src_ip = 0;
        m->src_unix_len = 0;
        if (dst->domain == AF_INET6) {
            memset(m->src_ip6, 0, 16);
        }
    }
    dst->dg_tail = (dst->dg_tail + 1) & (DGRAM_Q_CAP - 1);
    dst->dg_cnt++;
    sched_wake(dst);
    return (ssize_t)len;
}

static __attribute__((noinline)) ssize_t dgram_dequeue_smp(ksocket_t *s, bool to_user, uint64_t ptr, size_t len,
                             uint32_t flags, kdgram_meta_t *out_meta, uint32_t *out_dglen) {
    if (!s) return -EBADF;
    bool nb = s->nonblock || ((flags & MSG_DONTWAIT) != 0);
    uint64_t deadline = (s->rcvtimeo_ns > 0) ? (arch_time_ns() + s->rcvtimeo_ns) : 0;

    for (;;) {
        while (s->dg_cnt == 0) {
            if (s->closed || s->shut_rd) {
                if (out_meta) memset(out_meta, 0, sizeof(*out_meta));
                if (out_dglen) *out_dglen = 0;
                return 0;
            }
            if (s->type == SOCK_SEQPACKET && (s->peer_closed || (s->peer && s->peer->closed))) {
                if (out_meta) memset(out_meta, 0, sizeof(*out_meta));
                if (out_dglen) *out_dglen = 0;
                return 0;
            }
            if (nb) return -EAGAIN;
            if (deadline) {
                uint64_t now = arch_time_ns();
                if (now >= deadline) return -EAGAIN;
            }
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            uint64_t sleep_ns = 0;
            if (deadline) {
                uint64_t now = arch_time_ns();
                sleep_ns = (deadline > now) ? (deadline - now) : 1;
            }
            sched_sleep(s, sleep_ns);
        }
        if (s->rx_reserved_rd != 0) {
            if (s->closed || s->shut_rd) return 0;
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            s->rx_rd_waiters++;
            sched_sleep(&s->rx_reserved_rd, 100000ULL);
            s->rx_rd_waiters--;
            continue;
        }
        break;
    }

    const kdgram_meta_t *mp = &s->dg_q[s->dg_head];
    uint32_t m_off = mp->offset;
    uint32_t m_len = mp->len;
    kdgram_meta_t meta_copy;
    if (out_meta) meta_copy = *mp;
    uint32_t m_rx_bytes = mp->rx_bytes;
    uint16_t m_head_len = mp->head_len;
    uint16_t m_zc_npages = mp->zc_npages;
    uint32_t m_zc_idx = mp->zc_idx;
    size_t cpy = MIN(len, (size_t)m_len);
    bool adopted = false;

    if (m_zc_npages == 0) {
        if (cpy > 0 && to_user && !(flags & MSG_PEEK) && sock_can_unlock_uaccess(cpy, 512U)) {
            bool gone = false;
            int urc = sock_ring_read_smp_unlocked(s, (size_t)m_off, (size_t)m_rx_bytes, ptr, cpy, &gone);
            if (urc < 0) return -EFAULT;
            if (gone) {
                if (out_meta) *out_meta = meta_copy;
                if (out_dglen) *out_dglen = m_len;
                return (flags & MSG_TRUNC) ? (ssize_t)m_len : (ssize_t)cpy;
            }
        } else if (cpy > 0 && ring_copy_out(s, m_off, to_user, ptr, cpy) < 0) {
            return -EFAULT;
        }
    } else {
        size_t zc_bytes = (size_t)m_zc_npages << PAGE_SHIFT;
        size_t hcpy = MIN(cpy, (size_t)m_head_len);
        size_t zrem = (cpy > m_head_len) ? MIN(cpy - m_head_len, zc_bytes) : 0;
        size_t trem = (cpy > (size_t)m_head_len + zc_bytes) ? (cpy - m_head_len - zc_bytes) : 0;

        /* Copy head and tail BEFORE adopting middle pages so -EFAULT leaves queue intact */
        if (hcpy > 0 && ring_copy_out(s, m_off, to_user, ptr, hcpy) < 0) {
            return -EFAULT;
        }
        if (trem > 0) {
            size_t tail_off = ((size_t)m_off + m_head_len) & (s->rx_cap - 1);
            if (ring_copy_out(s, tail_off, to_user, ptr + m_head_len + zc_bytes, trem) < 0) {
                return -EFAULT;
            }
        }
        if (zrem > 0) {
            if (zrem == zc_bytes && to_user && !(flags & MSG_PEEK) &&
                (((ptr + m_head_len) & (PAGE_SIZE - 1)) == 0) && g_current && g_current->mm) {
                paddr_t pas[16];
                for (uint16_t i = 0; i < m_zc_npages; i++) {
                    pas[i] = s->dg_zc_pool[(m_zc_idx + i) & DG_ZC_POOL_MASK];
                }
                if (mm_adopt_pages(g_current->mm, (vaddr_t)(ptr + m_head_len),
                                   m_zc_npages, pas) == 0) {
                    adopted = true;
                }
            }
            if (!adopted) {
                size_t zdone = 0;
                for (uint16_t i = 0; i < m_zc_npages && zdone < zrem; i++) {
                    paddr_t pa = s->dg_zc_pool[(m_zc_idx + i) & DG_ZC_POOL_MASK];
                    size_t ch = MIN(PAGE_SIZE, zrem - zdone);
                    if (to_user) {
                        if (copy_to_user((vaddr_t)(ptr + m_head_len + zdone), pa_to_va(pa), ch) < 0) {
                            return -EFAULT;
                        }
                    } else {
                        memcpy((uint8_t *)(uintptr_t)(ptr + m_head_len + zdone), pa_to_va(pa), ch);
                    }
                    zdone += ch;
                }
            }
        }
    }

    if (out_meta) *out_meta = meta_copy;
    if (out_dglen) *out_dglen = m_len;
    if (!(flags & MSG_PEEK)) {
        if (m_zc_npages > 0) {
            if (!adopted) {
                for (uint16_t i = 0; i < m_zc_npages; i++) {
                    pmm_ref_dec(s->dg_zc_pool[(m_zc_idx + i) & DG_ZC_POOL_MASK]);
                }
            }
            s->dg_zc_head = (s->dg_zc_head + m_zc_npages) & DG_ZC_POOL_MASK;
            s->dg_zc_cnt -= m_zc_npages;
        }
        s->dg_cnt--;
        if (s->dg_cnt == 0 && s->rx_reserved_wr == 0) {
            s->dg_head = 0;
            s->dg_tail = 0;
            s->rx_head = 0;
            s->rx_tail = 0;
            s->rx_cnt  = 0;
            s->dg_zc_head = 0;
            s->dg_zc_tail = 0;
            s->dg_zc_cnt  = 0;
        } else {
            s->rx_head = (m_off + m_rx_bytes) & (s->rx_cap - 1);
            s->rx_cnt -= m_rx_bytes;
            s->dg_head = (s->dg_head + 1) & (DGRAM_Q_CAP - 1);
        }
        if (s->peer) {
            if (m_len >= 512U) sched_wake_kick(s->peer);
            else sched_wake(s->peer);
        }
    }
    return (flags & MSG_TRUNC) ? (ssize_t)m_len : (ssize_t)cpy;
}

static ssize_t dgram_dequeue(ksocket_t *s, bool to_user, uint64_t ptr, size_t len,
                             uint32_t flags, kdgram_meta_t *out_meta, uint32_t *out_dglen) {
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        return dgram_dequeue_smp(s, to_user, ptr, len, flags, out_meta, out_dglen);
    }
    if (!s) return -EBADF;
    bool nb = s->nonblock || ((flags & MSG_DONTWAIT) != 0);
    uint64_t deadline = (s->rcvtimeo_ns > 0) ? (arch_time_ns() + s->rcvtimeo_ns) : 0;

    while (s->dg_cnt == 0) {
        if (s->closed || s->shut_rd) {
            if (out_meta) memset(out_meta, 0, sizeof(*out_meta));
            if (out_dglen) *out_dglen = 0;
            return 0;
        }
        if (s->type == SOCK_SEQPACKET && (s->peer_closed || (s->peer && s->peer->closed))) {
            if (out_meta) memset(out_meta, 0, sizeof(*out_meta));
            if (out_dglen) *out_dglen = 0;
            return 0;
        }
        if (nb) return -EAGAIN;
        if (deadline) {
            uint64_t now = arch_time_ns();
            if (now >= deadline) return -EAGAIN;
        }
        if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        uint64_t sleep_ns = 0;
        if (deadline) {
            uint64_t now = arch_time_ns();
            sleep_ns = (deadline > now) ? (deadline - now) : 1;
        }
        sched_sleep(s, sleep_ns);
    }

    const kdgram_meta_t *mp = &s->dg_q[s->dg_head];
    uint32_t m_off = mp->offset;
    uint32_t m_len = mp->len;
    uint32_t m_rx_bytes = mp->rx_bytes;
    uint16_t m_head_len = mp->head_len;
    uint16_t m_zc_npages = mp->zc_npages;
    uint32_t m_zc_idx = mp->zc_idx;
    size_t cpy = MIN(len, (size_t)m_len);
    bool adopted = false;

    if (m_zc_npages == 0) {
        if (cpy > 0 && ring_copy_out(s, m_off, to_user, ptr, cpy) < 0) {
            return -EFAULT;
        }
    } else {
        size_t zc_bytes = (size_t)m_zc_npages << PAGE_SHIFT;
        size_t hcpy = MIN(cpy, (size_t)m_head_len);
        size_t zrem = (cpy > m_head_len) ? MIN(cpy - m_head_len, zc_bytes) : 0;
        size_t trem = (cpy > (size_t)m_head_len + zc_bytes) ? (cpy - m_head_len - zc_bytes) : 0;

        /* Copy head and tail BEFORE adopting middle pages so -EFAULT leaves queue intact */
        if (hcpy > 0 && ring_copy_out(s, m_off, to_user, ptr, hcpy) < 0) {
            return -EFAULT;
        }
        if (trem > 0) {
            size_t tail_off = ((size_t)m_off + m_head_len) & (s->rx_cap - 1);
            if (ring_copy_out(s, tail_off, to_user, ptr + m_head_len + zc_bytes, trem) < 0) {
                return -EFAULT;
            }
        }
        if (zrem > 0) {
            if (zrem == zc_bytes && to_user && !(flags & MSG_PEEK) &&
                (((ptr + m_head_len) & (PAGE_SIZE - 1)) == 0) && g_current && g_current->mm) {
                paddr_t pas[16];
                for (uint16_t i = 0; i < m_zc_npages; i++) {
                    pas[i] = s->dg_zc_pool[(m_zc_idx + i) & DG_ZC_POOL_MASK];
                }
                if (mm_adopt_pages(g_current->mm, (vaddr_t)(ptr + m_head_len),
                                   m_zc_npages, pas) == 0) {
                    adopted = true;
                }
            }
            if (!adopted) {
                size_t zdone = 0;
                for (uint16_t i = 0; i < m_zc_npages && zdone < zrem; i++) {
                    paddr_t pa = s->dg_zc_pool[(m_zc_idx + i) & DG_ZC_POOL_MASK];
                    size_t ch = MIN(PAGE_SIZE, zrem - zdone);
                    if (to_user) {
                        if (copy_to_user((vaddr_t)(ptr + m_head_len + zdone), pa_to_va(pa), ch) < 0) {
                            return -EFAULT;
                        }
                    } else {
                        memcpy((uint8_t *)(uintptr_t)(ptr + m_head_len + zdone), pa_to_va(pa), ch);
                    }
                    zdone += ch;
                }
            }
        }
    }

    if (out_meta) *out_meta = *mp;
    if (out_dglen) *out_dglen = m_len;
    if (!(flags & MSG_PEEK)) {
        if (m_zc_npages > 0) {
            if (!adopted) {
                for (uint16_t i = 0; i < m_zc_npages; i++) {
                    pmm_ref_dec(s->dg_zc_pool[(m_zc_idx + i) & DG_ZC_POOL_MASK]);
                }
            }
            s->dg_zc_head = (s->dg_zc_head + m_zc_npages) & DG_ZC_POOL_MASK;
            s->dg_zc_cnt -= m_zc_npages;
        }
        s->dg_cnt--;
        if (s->dg_cnt == 0) {
            s->dg_head = 0;
            s->dg_tail = 0;
            s->rx_head = 0;
            s->rx_tail = 0;
            s->rx_cnt  = 0;
            s->dg_zc_head = 0;
            s->dg_zc_tail = 0;
            s->dg_zc_cnt  = 0;
        } else {
            s->rx_head = (m_off + m_rx_bytes) & (s->rx_cap - 1);
            s->rx_cnt -= m_rx_bytes;
            s->dg_head = (s->dg_head + 1) & (DGRAM_Q_CAP - 1);
        }
        if (s->peer) sched_wake(s->peer);
    }
    return (flags & MSG_TRUNC) ? (ssize_t)m_len : (ssize_t)cpy;
}

static __attribute__((noinline)) ssize_t stream_read_ex_smp(ksocket_t *s, bool to_user, uint64_t ptr, size_t len, uint32_t flags) {
    if (!s) return -EBADF;
    if (len == 0) return 0;
    bool nb = s->nonblock || ((flags & MSG_DONTWAIT) != 0);
    bool waitall = ((flags & MSG_WAITALL) != 0) && !nb && !(flags & MSG_PEEK);
    uint64_t deadline = (s->rcvtimeo_ns > 0) ? (arch_time_ns() + s->rcvtimeo_ns) : 0;
    size_t total = 0;

    for (;;) {
        while (s->zc_cnt == 0 && s->rx_cnt == 0) {
            if (total > 0) return (ssize_t)total;
            if (s->closed || s->shut_rd || s->peer_closed || s->peer_shut_wr ||
                (s->peer && s->peer->closed)) {
                return 0;
            }
            if (!s->connected && !s->peer) {
                return s->listening ? -EINVAL : -ENOTCONN;
            }
            if (nb) return -EAGAIN;
            if (deadline) {
                uint64_t now = arch_time_ns();
                if (now >= deadline) return -EAGAIN;
            }
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            uint64_t sleep_ns = 0;
            if (deadline) {
                uint64_t now = arch_time_ns();
                sleep_ns = (deadline > now) ? (deadline - now) : 1;
            }
            sched_sleep(s, sleep_ns);
        }
        if (s->rx_reserved_rd != 0) {
            if (s->closed || s->shut_rd) return total > 0 ? (ssize_t)total : 0;
            if (proc_has_deliverable_signal(g_current)) return total > 0 ? (ssize_t)total : -ERESTARTSYS;
            s->rx_rd_waiters++;
            sched_sleep(&s->rx_reserved_rd, 100000ULL);
            s->rx_rd_waiters--;
            continue;
        }

        if (flags & MSG_PEEK) {
            size_t peeked = 0;
            size_t zi = s->zc_head;
            size_t zrem = s->zc_cnt;
            size_t zoff = s->zc_head_off;
            while (peeked < len && zrem > 0) {
                size_t ch = MIN(len - peeked, PAGE_SIZE - zoff);
                const uint8_t *src = (const uint8_t *)pa_to_va(s->zc_pages[zi]) + zoff;
                if (to_user) {
                    if (copy_to_user((vaddr_t)(ptr + peeked), src, ch) < 0) {
                        return peeked > 0 ? (ssize_t)peeked : -EFAULT;
                    }
                } else {
                    memcpy((uint8_t *)(uintptr_t)(ptr + peeked), src, ch);
                }
                peeked += ch;
                zoff = 0;
                zi = (zi + 1U) & SOCK_ZC_MASK;
                zrem--;
            }
            if (peeked < len && s->rx_cnt > 0) {
                size_t n = MIN(len - peeked, s->rx_cnt);
                if (ring_copy_out(s, s->rx_head, to_user, ptr + peeked, n) < 0) {
                    return peeked > 0 ? (ssize_t)peeked : -EFAULT;
                }
                peeked += n;
            }
            return (ssize_t)peeked;
        }

        /* Drain zero-copy loaned pages first (strict FIFO before rx_buf) */
        size_t iter_start = total;
        while (total < len && s->zc_cnt > 0) {
            if (to_user && s->zc_head_off == 0 &&
                (((ptr + total) & (PAGE_SIZE - 1)) == 0) &&
                (len - total) >= PAGE_SIZE && g_current && g_current->mm) {
                size_t np = MIN((len - total) >> PAGE_SHIFT, s->zc_cnt);
                if (np > 64) np = 64;
                paddr_t pas[64];
                for (size_t i = 0; i < np; i++) {
                    pas[i] = s->zc_pages[(s->zc_head + i) & SOCK_ZC_MASK];
                }
                if (mm_adopt_pages(g_current->mm, (vaddr_t)(ptr + total), np, pas) == 0) {
                    s->zc_head = (s->zc_head + np) & SOCK_ZC_MASK;
                    s->zc_cnt -= np;
                    if (s->zc_cnt == 0) {
                        s->zc_head = 0;
                        s->zc_tail = 0;
                    }
                    total += np << PAGE_SHIFT;
                    continue;
                }
            }
            size_t ch = MIN(len - total, PAGE_SIZE - s->zc_head_off);
            paddr_t pa = s->zc_pages[s->zc_head];
            const uint8_t *src = (const uint8_t *)pa_to_va(pa) + s->zc_head_off;
            if (to_user) {
                if (copy_to_user((vaddr_t)(ptr + total), src, ch) < 0) {
                    return total > 0 ? (ssize_t)total : -EFAULT;
                }
            } else {
                memcpy((uint8_t *)(uintptr_t)(ptr + total), src, ch);
            }
            total += ch;
            s->zc_head_off += ch;
            if (s->zc_head_off >= PAGE_SIZE) {
                pmm_ref_dec(pa);
                s->zc_head = (s->zc_head + 1U) & SOCK_ZC_MASK;
                s->zc_cnt--;
                s->zc_head_off = 0;
                if (s->zc_cnt == 0) {
                    s->zc_head = 0;
                    s->zc_tail = 0;
                }
            }
        }

        if (total < len && s->rx_cnt > 0) {
            size_t n = MIN(len - total, s->rx_cnt);
            if (to_user && sock_can_unlock_uaccess(n, 512U)) {
                bool gone = false;
                int urc = sock_ring_read_smp_unlocked(s, s->rx_head, n, ptr + total, n, &gone);
                if (urc < 0) return total > 0 ? (ssize_t)total : -EFAULT;
                if (gone) return (ssize_t)(total + n);
            } else {
                if (ring_copy_out(s, s->rx_head, to_user, ptr + total, n) < 0) {
                    return total > 0 ? (ssize_t)total : -EFAULT;
                }
            }
            s->rx_cnt -= n;
            if (s->rx_cnt == 0 && s->rx_reserved_wr == 0) {
                s->rx_head = 0;
                s->rx_tail = 0;
            } else {
                s->rx_head = (s->rx_head + n) & (s->rx_cap - 1);
            }
            total += n;
        }

        if (s->peer) {
            if ((total - iter_start) >= 512U) sched_wake_kick(s->peer);
            else if (s->zc_cnt == 0 && s->rx_cnt == 0) sched_wake(s->peer);
            else sched_wake_n(s->peer, 1);
        }
        if (!waitall || total >= len) return (ssize_t)total;
    }
}

static ssize_t stream_read_ex(ksocket_t *s, bool to_user, uint64_t ptr, size_t len, uint32_t flags) {
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        return stream_read_ex_smp(s, to_user, ptr, len, flags);
    }
    if (!s) return -EBADF;
    if (len == 0) return 0;
    bool nb = s->nonblock || ((flags & MSG_DONTWAIT) != 0);
    bool waitall = ((flags & MSG_WAITALL) != 0) && !nb && !(flags & MSG_PEEK);
    uint64_t deadline = (s->rcvtimeo_ns > 0) ? (arch_time_ns() + s->rcvtimeo_ns) : 0;
    size_t total = 0;

    for (;;) {
        while (s->zc_cnt == 0 && s->rx_cnt == 0) {
            if (total > 0) return (ssize_t)total;
            if (s->closed || s->shut_rd || s->peer_closed || s->peer_shut_wr ||
                (s->peer && s->peer->closed)) {
                return 0;
            }
            if (!s->connected && !s->peer) {
                return s->listening ? -EINVAL : -ENOTCONN;
            }
            if (nb) return -EAGAIN;
            if (deadline) {
                uint64_t now = arch_time_ns();
                if (now >= deadline) return -EAGAIN;
            }
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            uint64_t sleep_ns = 0;
            if (deadline) {
                uint64_t now = arch_time_ns();
                sleep_ns = (deadline > now) ? (deadline - now) : 1;
            }
            sched_sleep(s, sleep_ns);
        }

        if (flags & MSG_PEEK) {
            size_t peeked = 0;
            size_t zi = s->zc_head;
            size_t zrem = s->zc_cnt;
            size_t zoff = s->zc_head_off;
            while (peeked < len && zrem > 0) {
                size_t ch = MIN(len - peeked, PAGE_SIZE - zoff);
                const uint8_t *src = (const uint8_t *)pa_to_va(s->zc_pages[zi]) + zoff;
                if (to_user) {
                    if (copy_to_user((vaddr_t)(ptr + peeked), src, ch) < 0) {
                        return peeked > 0 ? (ssize_t)peeked : -EFAULT;
                    }
                } else {
                    memcpy((uint8_t *)(uintptr_t)(ptr + peeked), src, ch);
                }
                peeked += ch;
                zoff = 0;
                zi = (zi + 1U) & SOCK_ZC_MASK;
                zrem--;
            }
            if (peeked < len && s->rx_cnt > 0) {
                size_t n = MIN(len - peeked, s->rx_cnt);
                if (ring_copy_out(s, s->rx_head, to_user, ptr + peeked, n) < 0) {
                    return peeked > 0 ? (ssize_t)peeked : -EFAULT;
                }
                peeked += n;
            }
            return (ssize_t)peeked;
        }

        /* Drain zero-copy loaned pages first (strict FIFO before rx_buf) */
        while (total < len && s->zc_cnt > 0) {
            if (to_user && s->zc_head_off == 0 &&
                (((ptr + total) & (PAGE_SIZE - 1)) == 0) &&
                (len - total) >= PAGE_SIZE && g_current && g_current->mm) {
                size_t np = MIN((len - total) >> PAGE_SHIFT, s->zc_cnt);
                if (np > 64) np = 64;
                paddr_t pas[64];
                for (size_t i = 0; i < np; i++) {
                    pas[i] = s->zc_pages[(s->zc_head + i) & SOCK_ZC_MASK];
                }
                if (mm_adopt_pages(g_current->mm, (vaddr_t)(ptr + total), np, pas) == 0) {
                    s->zc_head = (s->zc_head + np) & SOCK_ZC_MASK;
                    s->zc_cnt -= np;
                    if (s->zc_cnt == 0) {
                        s->zc_head = 0;
                        s->zc_tail = 0;
                    }
                    total += np << PAGE_SHIFT;
                    continue;
                }
            }
            size_t ch = MIN(len - total, PAGE_SIZE - s->zc_head_off);
            paddr_t pa = s->zc_pages[s->zc_head];
            const uint8_t *src = (const uint8_t *)pa_to_va(pa) + s->zc_head_off;
            if (to_user) {
                if (copy_to_user((vaddr_t)(ptr + total), src, ch) < 0) {
                    return total > 0 ? (ssize_t)total : -EFAULT;
                }
            } else {
                memcpy((uint8_t *)(uintptr_t)(ptr + total), src, ch);
            }
            total += ch;
            s->zc_head_off += ch;
            if (s->zc_head_off >= PAGE_SIZE) {
                pmm_ref_dec(pa);
                s->zc_head = (s->zc_head + 1U) & SOCK_ZC_MASK;
                s->zc_cnt--;
                s->zc_head_off = 0;
                if (s->zc_cnt == 0) {
                    s->zc_head = 0;
                    s->zc_tail = 0;
                }
            }
        }

        if (total < len && s->rx_cnt > 0) {
            size_t n = MIN(len - total, s->rx_cnt);
            if (ring_copy_out(s, s->rx_head, to_user, ptr + total, n) < 0) {
                return total > 0 ? (ssize_t)total : -EFAULT;
            }
            s->rx_cnt -= n;
            if (s->rx_cnt == 0) {
                s->rx_head = 0;
                s->rx_tail = 0;
            } else {
                s->rx_head = (s->rx_head + n) & (s->rx_cap - 1);
            }
            total += n;
        }

        if (s->peer) {
            if (s->zc_cnt == 0 && s->rx_cnt == 0) sched_wake(s->peer);
            else sched_wake_n(s->peer, 1);
        }
        if (!waitall || total >= len) return (ssize_t)total;
    }
}

static __attribute__((noinline)) ssize_t stream_write_ex_smp(ksocket_t *s, bool from_user, uint64_t ptr, size_t len, uint32_t flags) {
    if (!s) return -EBADF;
    if (s->shut_wr) return -EPIPE;
    ksocket_t *dst = s->peer;
    if (!dst || dst->closed || dst->shut_rd || s->peer_closed) return -EPIPE;
    if (len == 0) return 0;

    bool nb = s->nonblock || ((flags & MSG_DONTWAIT) != 0);
    uint64_t deadline = (s->sndtimeo_ns > 0) ? (arch_time_ns() + s->sndtimeo_ns) : 0;
    size_t written = 0;

    while (written < len) {
        if (s->closed || s->shut_wr || s->peer_closed || s->peer != dst ||
            dst->closed || dst->defer_free || dst->shut_rd) {
            return written > 0 ? (ssize_t)written : -EPIPE;
        }
        if (dst->rx_reserved_wr != 0) {
            if (nb) return written > 0 ? (ssize_t)written : -EAGAIN;
            if (proc_has_deliverable_signal(g_current)) {
                return written > 0 ? (ssize_t)written : -ERESTARTSYS;
            }
            dst->rx_wr_waiters++;
            dst->io_in_flight++;
            sched_sleep(&dst->rx_reserved_wr, 100000ULL);
            dst->rx_wr_waiters--;
            bool gone = dst->closed || dst->defer_free;
            sock_io_done(dst);
            if (gone) return written > 0 ? (ssize_t)written : -EPIPE;
            continue;
        }

        /* Zero-copy CoW page-loan fast path for page-aligned INET/INET6 stream writes */
        if (from_user && (s->domain == AF_INET || s->domain == AF_INET6) &&
            !dst->zc_disabled && dst->rx_cnt == 0 && dst->rx_reserved_wr == 0 && dst->rx_reserved_rd == 0 &&
            (((ptr + written) & (PAGE_SIZE - 1)) == 0) &&
            (len - written) >= 2 * PAGE_SIZE && g_current && g_current->mm) {
            if (dst->zc_cnt < SOCK_ZC_CAP) {
                if (!dst->zc_pages) {
                    dst->zc_pages = (paddr_t *)kmalloc(SOCK_ZC_CAP * sizeof(paddr_t));
                }
                if (dst->zc_pages) {
                    size_t avail_pgs = SOCK_ZC_CAP - dst->zc_cnt;
                    size_t want_pgs = MIN((len - written) >> PAGE_SHIFT, avail_pgs);
                    if (want_pgs > 64) want_pgs = 64;
                    paddr_t pas[64];
                    bool src_mod = false;
                    size_t got = mm_loan_pages(g_current->mm, (vaddr_t)(ptr + written),
                                               want_pgs, pas, &src_mod);
                    if (src_mod) {
                        if (++dst->zc_dirty_streak >= 4) dst->zc_disabled = true;
                    } else if (got > 0) {
                        dst->zc_dirty_streak = 0;
                    }
                    if (got > 0) {
                        for (size_t i = 0; i < got; i++) {
                            dst->zc_pages[dst->zc_tail] = pas[i];
                            dst->zc_tail = (dst->zc_tail + 1U) & SOCK_ZC_MASK;
                        }
                        dst->zc_cnt += got;
                        written += got << PAGE_SHIFT;
                        sched_wake_kick(dst);
                        continue;
                    }
                }
            } else {
                if (nb) return written > 0 ? (ssize_t)written : -EAGAIN;
                if (deadline) {
                    uint64_t now = arch_time_ns();
                    if (now >= deadline) return written > 0 ? (ssize_t)written : -EAGAIN;
                }
                if (proc_has_deliverable_signal(g_current)) {
                    return written > 0 ? (ssize_t)written : -ERESTARTSYS;
                }
                sched_wake_kick(dst);
                uint64_t sleep_ns = 0;
                if (deadline) {
                    uint64_t now = arch_time_ns();
                    sleep_ns = (deadline > now) ? (deadline - now) : 1;
                }
                sched_sleep(s, sleep_ns);
                continue;
            }
        }

        int rc = sock_ensure_rx_for(dst, len - written);
        if (rc < 0) return written > 0 ? (ssize_t)written : rc;

        size_t max_cap = dst->rx_grow_capped ? dst->rx_cap : sock_stream_max_cap(dst);
        size_t total_used = sock_stream_total_bytes(dst) + dst->rx_reserved_wr;
        size_t ring_free = (dst->rx_cap > dst->rx_cnt + dst->rx_reserved_wr)
                         ? (dst->rx_cap - dst->rx_cnt - dst->rx_reserved_wr) : 0;
        size_t total_free = (max_cap > total_used) ? (max_cap - total_used) : 0;
        size_t avail = MIN(ring_free, total_free);

        if (avail == 0) {
            if (!dst->rx_grow_capped && dst->rx_cap < sock_stream_max_cap(dst) &&
                ring_free == 0 && total_free > 0 && sock_grow_stream_rx(dst) == 0) {
                continue;
            }
            if (nb) return written > 0 ? (ssize_t)written : -EAGAIN;
            if (deadline) {
                uint64_t now = arch_time_ns();
                if (now >= deadline) return written > 0 ? (ssize_t)written : -EAGAIN;
            }
            if (proc_has_deliverable_signal(g_current)) {
                return written > 0 ? (ssize_t)written : -ERESTARTSYS;
            }
            sched_wake_kick(dst);
            uint64_t sleep_ns = 0;
            if (deadline) {
                uint64_t now = arch_time_ns();
                sleep_ns = (deadline > now) ? (deadline - now) : 1;
            }
            sched_sleep(s, sleep_ns);
            continue;
        }
        if (dst->rx_cnt == 0 && dst->rx_reserved_wr == 0 && dst->rx_reserved_rd == 0) {
            dst->rx_head = 0;
            dst->rx_tail = 0;
        }
        size_t chunk = MIN(len - written, avail);
        if (from_user && sock_can_unlock_uaccess(chunk, 512U)) {
            int urc = sock_ring_write_smp_unlocked(dst, s, ptr + written, chunk);
            if (urc < 0) return written > 0 ? (ssize_t)written : urc;
        } else {
            if (ring_copy_in(dst, from_user, ptr + written, chunk) < 0) {
                return written > 0 ? (ssize_t)written : -EFAULT;
            }
        }
        written += chunk;
        if (chunk >= 512U) sched_wake_kick(dst);
        else sched_wake(dst);
    }
    return (ssize_t)written;
}

static ssize_t stream_write_ex(ksocket_t *s, bool from_user, uint64_t ptr, size_t len, uint32_t flags) {
    if (__builtin_expect(g_smp_online_cpus > 1U, 0)) {
        return stream_write_ex_smp(s, from_user, ptr, len, flags);
    }
    if (!s) return -EBADF;
    if (s->shut_wr) return -EPIPE;
    ksocket_t *dst = s->peer;
    if (!dst || dst->closed || dst->shut_rd || s->peer_closed) return -EPIPE;
    if (len == 0) return 0;

    bool nb = s->nonblock || ((flags & MSG_DONTWAIT) != 0);
    uint64_t deadline = (s->sndtimeo_ns > 0) ? (arch_time_ns() + s->sndtimeo_ns) : 0;
    size_t written = 0;

    while (written < len) {
        if (dst->closed || dst->shut_rd || s->shut_wr || s->peer_closed) {
            return written > 0 ? (ssize_t)written : -EPIPE;
        }

        /* Zero-copy CoW page-loan fast path for page-aligned INET/INET6 stream writes */
        if (from_user && (s->domain == AF_INET || s->domain == AF_INET6) &&
            !dst->zc_disabled && dst->rx_cnt == 0 &&
            (((ptr + written) & (PAGE_SIZE - 1)) == 0) &&
            (len - written) >= 2 * PAGE_SIZE && g_current && g_current->mm) {
            if (dst->zc_cnt < SOCK_ZC_CAP) {
                if (!dst->zc_pages) {
                    dst->zc_pages = (paddr_t *)kmalloc(SOCK_ZC_CAP * sizeof(paddr_t));
                }
                if (dst->zc_pages) {
                    size_t avail_pgs = SOCK_ZC_CAP - dst->zc_cnt;
                    size_t want_pgs = MIN((len - written) >> PAGE_SHIFT, avail_pgs);
                    if (want_pgs > 64) want_pgs = 64;
                    paddr_t pas[64];
                    bool src_mod = false;
                    size_t got = mm_loan_pages(g_current->mm, (vaddr_t)(ptr + written),
                                               want_pgs, pas, &src_mod);
                    if (src_mod) {
                        if (++dst->zc_dirty_streak >= 4) dst->zc_disabled = true;
                    } else if (got > 0) {
                        dst->zc_dirty_streak = 0;
                    }
                    if (got > 0) {
                        for (size_t i = 0; i < got; i++) {
                            dst->zc_pages[dst->zc_tail] = pas[i];
                            dst->zc_tail = (dst->zc_tail + 1U) & SOCK_ZC_MASK;
                        }
                        dst->zc_cnt += got;
                        written += got << PAGE_SHIFT;
                        sched_wake(dst);
                        continue;
                    }
                }
            } else {
                if (nb) return written > 0 ? (ssize_t)written : -EAGAIN;
                if (deadline) {
                    uint64_t now = arch_time_ns();
                    if (now >= deadline) return written > 0 ? (ssize_t)written : -EAGAIN;
                }
                if (proc_has_deliverable_signal(g_current)) {
                    return written > 0 ? (ssize_t)written : -ERESTARTSYS;
                }
                sched_wake(dst);
                uint64_t sleep_ns = 0;
                if (deadline) {
                    uint64_t now = arch_time_ns();
                    sleep_ns = (deadline > now) ? (deadline - now) : 1;
                }
                sched_sleep(s, sleep_ns);
                continue;
            }
        }

        int rc = sock_ensure_rx_for(dst, len - written);
        if (rc < 0) return written > 0 ? (ssize_t)written : rc;

        size_t max_cap = dst->rx_grow_capped ? dst->rx_cap : sock_stream_max_cap(dst);
        size_t total_used = sock_stream_total_bytes(dst);
        size_t ring_free = dst->rx_cap - dst->rx_cnt;
        size_t total_free = (max_cap > total_used) ? (max_cap - total_used) : 0;
        size_t avail = MIN(ring_free, total_free);

        if (avail == 0) {
            if (!dst->rx_grow_capped && dst->rx_cap < sock_stream_max_cap(dst) &&
                ring_free == 0 && total_free > 0 && sock_grow_stream_rx(dst) == 0) {
                continue;
            }
            if (nb) return written > 0 ? (ssize_t)written : -EAGAIN;
            if (deadline) {
                uint64_t now = arch_time_ns();
                if (now >= deadline) return written > 0 ? (ssize_t)written : -EAGAIN;
            }
            if (proc_has_deliverable_signal(g_current)) {
                return written > 0 ? (ssize_t)written : -ERESTARTSYS;
            }
            sched_wake(dst);
            uint64_t sleep_ns = 0;
            if (deadline) {
                uint64_t now = arch_time_ns();
                sleep_ns = (deadline > now) ? (deadline - now) : 1;
            }
            sched_sleep(s, sleep_ns);
            continue;
        }
        if (dst->rx_cnt == 0) {
            dst->rx_head = 0;
            dst->rx_tail = 0;
        }
        size_t chunk = MIN(len - written, avail);
        if (ring_copy_in(dst, from_user, ptr + written, chunk) < 0) {
            return written > 0 ? (ssize_t)written : -EFAULT;
        }
        written += chunk;
        sched_wake(dst);
    }
    return (ssize_t)written;
}

static ssize_t sock_send_internal(proc_t *p, ksocket_t *s, bool from_user, uint64_t ptr, size_t len,
                                  uint32_t flags, const uint8_t *dest_sa, int dest_len) {
    if (!s) return -EBADF;
    if (s->shut_wr) return -EPIPE;

    if (s->domain == AF_NETLINK) {
        return -ECONNREFUSED;
    }

    if (s->type == SOCK_STREAM) {
        return stream_write_ex(s, from_user, ptr, len, flags);
    }

    if (s->type == SOCK_SEQPACKET) {
        if (!s->peer || s->peer->closed || s->peer_closed) return -EPIPE;
        bool nb = s->nonblock || ((flags & MSG_DONTWAIT) != 0);
        return dgram_enqueue(s->peer, s, from_user, ptr, len, true, nb);
    }

    /* SOCK_DGRAM / SOCK_RAW */
    if (flags & MSG_OOB) return -EOPNOTSUPP;
    if ((s->domain == AF_INET || s->domain == AF_INET6) && len > MAX_UDP_PAYLOAD) {
        return -EMSGSIZE;
    }

    if (s->domain == AF_INET || s->domain == AF_INET6) {
        uint16_t dst_port = 0;
        int dst_domain = s->domain;
        bool dst_is_v4 = (s->domain == AF_INET);

        if (dest_sa && dest_len > 0) {
            if (dest_len < 2) return -EINVAL;
            uint16_t fam = *(const uint16_t *)dest_sa;
            if (fam == AF_INET) {
                if (dest_len < 16) return -EINVAL;
                dst_port = (uint16_t)((dest_sa[2] << 8) | dest_sa[3]);
                dst_domain = AF_INET;
                dst_is_v4 = true;
            } else if (fam == AF_INET6) {
                if (dest_len < 28) return -EINVAL;
                dst_port = (uint16_t)((dest_sa[2] << 8) | dest_sa[3]);
                dst_domain = AF_INET6;
                uint32_t v4 = 0;
                dst_is_v4 = ip6_is_v4mapped(dest_sa + 8, &v4);
            } else {
                return -EAFNOSUPPORT;
            }
        } else if (s->connected) {
            dst_port = s->peer_port;
            dst_is_v4 = s->peer_is_v4;
        } else {
            return -EDESTADDRREQ;
        }

        sock_autobind_inet(s);
        ksocket_t *dst = udp_lookup_dst(s, dst_domain, dst_port, dst_is_v4);
        if (!dst) {
            /* Linux UDP to unbound loopback port: either silently drops or returns len (unconnected) */
            /* Validate user buffer first so bad pointers return EFAULT */
            if (from_user && len > 0) {
                uint8_t probe;
                if (copy_from_user(&probe, (vaddr_t)ptr, 1) < 0) return -EFAULT;
            }
            return (ssize_t)len;
        }
        return dgram_enqueue(dst, s, from_user, ptr, len, false, true);
    }

    /* AF_UNIX SOCK_DGRAM */
    ksocket_t *dst = s->peer;
    if (dest_sa && dest_len > 2) {
        uint16_t fam = *(const uint16_t *)dest_sa;
        if (fam != AF_UNIX) return -EAFNOSUPPORT;
        if (dest_sa[2] == '\0') {
            size_t plen = MIN((size_t)(dest_len - 2), sizeof(s->unix_path));
            dst = unix_lookup_bound(SOCK_DGRAM, false, (const char *)(dest_sa + 2), plen, NULL);
        } else {
            char upath[108], norm[MAX_PATH];
            size_t plen = MIN((size_t)(dest_len - 2), sizeof(upath) - 1);
            memcpy(upath, dest_sa + 2, plen);
            upath[plen] = '\0';
            if (vfs_normalize_path(p ? p->cwd : "/", upath, norm, sizeof(norm)) < 0) {
                strncpy(norm, upath, sizeof(norm) - 1);
                norm[sizeof(norm) - 1] = '\0';
            }
            dst = unix_lookup_bound(SOCK_DGRAM, false, upath, strlen(upath), norm);
        }
    } else if (!dst && s->connected && s->peer_unix_len > 0) {
        dst = unix_lookup_bound(SOCK_DGRAM, false, s->peer_unix_path, s->peer_unix_len, s->peer_unix_path);
    }
    if (!dst) return s->connected ? -ECONNREFUSED : -ENOTCONN;
    bool nb = s->nonblock || ((flags & MSG_DONTWAIT) != 0);
    return dgram_enqueue(dst, s, from_user, ptr, len, true, nb);
}

void ksocket_set_nonblock(ksocket_t *s, bool nonblock) {
    if (s) s->nonblock = nonblock;
}

bool ksocket_can_read(ksocket_t *s) {
    if (!s) return true;
    if (s->listening) {
        if (g_current) s->listener_pid = g_current->pid;
        return s->accept_cnt > 0 || s->closed;
    }
    if (sock_is_dgram_mode(s)) {
        if (s->dg_cnt > 0 || s->closed || s->shut_rd) return true;
        if (s->type == SOCK_SEQPACKET && (s->peer_closed || s->peer_shut_wr || (s->peer && s->peer->closed))) return true;
        return false;
    }
    return s->zc_cnt > 0 || s->rx_cnt > 0 || s->peer_closed || s->peer_shut_wr || (s->peer && s->peer->closed) || s->closed || s->shut_rd;
}

bool ksocket_can_write(ksocket_t *s) {
    if (!s) return true;
    if (s->type == SOCK_DGRAM || s->type == SOCK_RAW || s->domain == AF_NETLINK) return true;
    if (!s->peer || s->peer_closed || s->shut_wr) return true;
    if (s->peer->closed) return true;
    if (s->type == SOCK_SEQPACKET) {
        return s->peer->dg_cnt < DGRAM_Q_CAP && s->peer->rx_cnt < sock_dgram_max_cap(s->peer);
    }
    size_t max_cap = s->peer->rx_grow_capped ? s->peer->rx_cap : sock_stream_max_cap(s->peer);
    return sock_stream_total_bytes(s->peer) < max_cap;
}

bool ksocket_is_dgram(ksocket_t *s) {
    return s && sock_is_dgram_mode(s);
}

int32_t ksocket_fionread(ksocket_t *s) {
    if (!s) return 0;
    if (sock_is_dgram_mode(s)) {
        if (s->dg_cnt == 0 || !s->dg_q) return 0;
        return (int32_t)s->dg_q[s->dg_head].len;
    }
    return (int32_t)MIN(sock_stream_total_bytes(s), (size_t)0x7FFFFFFFU);
}

int64_t ksocket_ioctl(ksocket_t *s, uint64_t req, uint64_t arg) {
    if (req == SIOCATMARK) {
        if (!s || s->type != SOCK_STREAM) return -ENOTTY;
        int32_t atmark = 0;
        if (copy_to_user(arg, &atmark, sizeof(atmark)) < 0) return -EFAULT;
        return 0;
    }
    if (req == SIOCSIFFLAGS) {
        uint8_t ifr[40];
        if (copy_from_user(ifr, arg, sizeof(ifr)) < 0) return -EFAULT;
        ifr[15] = '\0';
        if (strcmp((char *)ifr, "lo") != 0 && ifr[0] != '\0') return -ENODEV;
        return 0;
    }
    if (req == SIOCGIFCONF) {
        struct { int32_t ifc_len; uint32_t _pad; vaddr_t ifc_buf; } ifc;
        if (copy_from_user(&ifc, arg, sizeof(ifc)) < 0) return -EFAULT;
        /* struct ifreq is 40 bytes on 64-bit Linux: char ifr_name[16] + sockaddr(16) + pad(8) */
        uint8_t ifr[40];
        memset(ifr, 0, sizeof(ifr));
        strcpy((char *)ifr, "lo");
        *(uint16_t *)(ifr + 16) = AF_INET;
        ifr[20] = 127; ifr[21] = 0; ifr[22] = 0; ifr[23] = 1;
        if (ifc.ifc_buf == 0) {
            ifc.ifc_len = 40;
        } else {
            if (ifc.ifc_len < 0) return -EINVAL;
            if (ifc.ifc_len >= 40) {
                if (copy_to_user(ifc.ifc_buf, ifr, 40) < 0) return -EFAULT;
                ifc.ifc_len = 40;
            } else {
                ifc.ifc_len = 0;
            }
        }
        if (copy_to_user(arg, &ifc, sizeof(ifc)) < 0) return -EFAULT;
        return 0;
    }
    if (req == SIOCGIFFLAGS || req == SIOCGIFADDR || req == SIOCGIFNETMASK ||
        req == SIOCGIFMTU || req == SIOCGIFINDEX) {
        uint8_t ifr[40];
        if (copy_from_user(ifr, arg, sizeof(ifr)) < 0) return -EFAULT;
        ifr[15] = '\0';
        if (strcmp((char *)ifr, "lo") != 0 && ifr[0] != '\0') return -ENODEV;
        memset(ifr + 16, 0, 24);
        if (req == SIOCGIFFLAGS) {
            int16_t fl = (int16_t)(IFF_UP | IFF_LOOPBACK | IFF_RUNNING);
            memcpy(ifr + 16, &fl, sizeof(fl));
        } else if (req == SIOCGIFADDR) {
            *(uint16_t *)(ifr + 16) = AF_INET;
            ifr[20] = 127; ifr[21] = 0; ifr[22] = 0; ifr[23] = 1;
        } else if (req == SIOCGIFNETMASK) {
            *(uint16_t *)(ifr + 16) = AF_INET;
            ifr[20] = 255; ifr[21] = 0; ifr[22] = 0; ifr[23] = 0;
        } else if (req == SIOCGIFMTU) {
            int32_t mtu = 65536;
            memcpy(ifr + 16, &mtu, sizeof(mtu));
        } else if (req == SIOCGIFINDEX) {
            int32_t idx = 1;
            memcpy(ifr + 16, &idx, sizeof(idx));
        }
        if (copy_to_user(arg, ifr, sizeof(ifr)) < 0) return -EFAULT;
        return 0;
    }
    return -ENOTTY;
}

ssize_t ksocket_read(ksocket_t *s, void *buf, size_t len) {
    if (!s) return -EBADF;
    if (sock_is_dgram_mode(s)) {
        return dgram_dequeue(s, false, (uint64_t)(uintptr_t)buf, len, 0, NULL, NULL);
    }
    return stream_read_ex(s, false, (uint64_t)(uintptr_t)buf, len, 0);
}

ssize_t ksocket_write(ksocket_t *s, const void *buf, size_t len) {
    if (!s) return -EBADF;
    return sock_send_internal(proc_current(), s, false, (uint64_t)(uintptr_t)buf, len, 0, NULL, 0);
}

ssize_t ksocket_read_user(ksocket_t *s, vaddr_t ubuf, size_t len) {
    if (!s) return -EBADF;
    if (sock_is_dgram_mode(s)) {
        return dgram_dequeue(s, true, (uint64_t)ubuf, len, 0, NULL, NULL);
    }
    return stream_read_ex(s, true, (uint64_t)ubuf, len, 0);
}

ssize_t ksocket_write_user(ksocket_t *s, vaddr_t ubuf, size_t len) {
    if (!s) return -EBADF;
    proc_t *p = proc_current();
    ssize_t r = sock_send_internal(p, s, true, (uint64_t)ubuf, len, 0, NULL, 0);
    if (r == -EPIPE && p) proc_send_signal(p, SIGPIPE);
    return r;
}

bool ksocket_is_netlink(ksocket_t *s) {
    return s && !s->closed && s->domain == AF_NETLINK;
}

bool ksocket_is_connected(ksocket_t *s) {
    return s && !s->closed && (s->connected || s->peer != NULL || s->peer_closed);
}

int ksocket_netlink_inject(ksocket_t *s, const void *data, size_t len) {
    if (!s || s->closed || s->domain != AF_NETLINK || !data || len == 0) return -EINVAL;
    ssize_t r = dgram_enqueue(s, NULL, false, (uint64_t)(uintptr_t)data, len, false, true);
    return (r < 0) ? (int)r : 0;
}

void ksocket_close(ksocket_t *s) {
    if (!s) return;
    int slot = s->slot;
    if (slot >= 0 && slot < MAX_SOCKETS && g_socks[slot] == s) {
        g_socks[slot] = NULL;
        while (g_max_sock_slot >= 0 && !g_socks[g_max_sock_slot]) {
            g_max_sock_slot--;
        }
    }
    if (s->type == SOCK_DGRAM) g_udp_table_gen++;
    s->closed = true;
    sched_wake(s);
    if (s->rx_wr_waiters > 0) sched_wake(&s->rx_reserved_wr);
    if (s->rx_rd_waiters > 0) sched_wake(&s->rx_reserved_rd);
    if (s->peer) {
        ksocket_t *peer = s->peer;
        s->peer = NULL;
        if (peer->peer == s) {
            peer->peer = NULL;
            peer->peer_closed = true;
            sched_wake(peer);
        }
    }
    if (s->accept_q) {
        for (int i = 0; i < s->accept_cnt; i++) {
            if (s->accept_q[i]) {
                ksocket_close(s->accept_q[i]);
                s->accept_q[i] = NULL;
            }
        }
        kfree(s->accept_q);
        s->accept_q = NULL;
    }
    s->accept_cnt = 0;
    if (s->io_in_flight > 0) {
        s->defer_free = true;
        return;
    }
    sock_zc_release_all(s);
    if (s->rx_buf) { kfree(s->rx_buf); s->rx_buf = NULL; }
    if (s->dg_q)   { kfree(s->dg_q);   s->dg_q = NULL; }
    kfree(s);
}

static int install_sock_fd(proc_t *p, ksocket_t *s, uint32_t fd_flags) {
    file_t *f = file_alloc();
    if (!f) return -ENOMEM;
    f->type = FILE_TYPE_SOCKET;
    f->flags = O_RDWR | (s->nonblock ? O_NONBLOCK : 0);
    f->sock = s;
    strcpy(f->path, "socket");
    int fd = fd_alloc(p->fdt, f, fd_flags, 0);
    if (fd < 0) { f->sock = NULL; file_unref(f); return fd; }
    return fd;
}

static int get_socket_file(proc_t *p, int fd, file_t **out) {
    file_t *f = fd_get(p->fdt, fd);
    if (!f || (f->flags & O_PATH)) return -EBADF;
    if (f->type != FILE_TYPE_SOCKET || !f->sock) return -ENOTSOCK;
    *out = f;
    return 0;
}

static int format_dgram_src(const ksocket_t *s, const kdgram_meta_t *m, uint8_t out_sa[112]) {
    if (s->domain == AF_INET || s->domain == AF_INET6) {
        return (int)format_inet_addr(s->domain, m->src_port, m->src_ip,
                                     m->src_ip6, m->src_is_v4, true, out_sa);
    }
    if (s->domain == AF_UNIX) {
        memset(out_sa, 0, 112);
        *(uint16_t *)out_sa = AF_UNIX;
        if (m->src_unix_len > 0) {
            size_t pl = MIN((size_t)m->src_unix_len, (size_t)108);
            memcpy(out_sa + 2, m->src_unix_path, pl);
            return (int)(2 + pl + (m->src_unix_path[0] == '\0' ? 0 : 1));
        }
        return 2;
    }
    if (s->domain == AF_NETLINK) {
        memset(out_sa, 0, 12);
        *(uint16_t *)out_sa = AF_NETLINK;
        return 12;
    }
    return 0;
}

static ssize_t do_sendmsg_one(proc_t *p, ksocket_t *s, vaddr_t umh, uint32_t flags) {
    struct linux_msghdr mh;
    if (copy_from_user(&mh, umh, sizeof(mh)) < 0) return -EFAULT;
    if (mh.msg_iovlen > 1024) return -EMSGSIZE;
    if ((int32_t)mh.msg_namelen < 0) return -EINVAL;

    uint8_t dest_sa[128];
    int dest_len = 0;
    if (mh.msg_name && mh.msg_namelen > 0) {
        if (mh.msg_namelen > sizeof(dest_sa)) return -EINVAL;
        if (copy_from_user(dest_sa, mh.msg_name, mh.msg_namelen) < 0) return -EFAULT;
        dest_len = (int)mh.msg_namelen;
    }

    if (mh.msg_iovlen == 0) {
        ssize_t r = sock_send_internal(p, s, false, 0, 0, flags,
                                       dest_len ? dest_sa : NULL, dest_len);
        if (r == -EPIPE && !(flags & MSG_NOSIGNAL)) proc_send_signal(p, SIGPIPE);
        return r;
    }

    struct sock_iovec stack_iovs[16];
    struct sock_iovec *iovs = (mh.msg_iovlen <= 16)
                              ? stack_iovs
                              : (struct sock_iovec *)kmalloc(mh.msg_iovlen * sizeof(struct sock_iovec));
    if (!iovs) return -ENOMEM;
    if (copy_from_user(iovs, mh.msg_iov, mh.msg_iovlen * sizeof(struct sock_iovec)) < 0) {
        if (iovs != stack_iovs) kfree(iovs);
        return -EFAULT;
    }

    ssize_t total = 0;
    if (sock_is_dgram_mode(s)) {
        /* Gather all iovecs into a single datagram to preserve message boundaries */
        size_t sum = 0;
        for (size_t i = 0; i < mh.msg_iovlen; i++) {
            if (iovs[i].iov_len > (1ULL << 24) || sum + iovs[i].iov_len > (1ULL << 24)) {
                if (iovs != stack_iovs) kfree(iovs);
                return -EMSGSIZE;
            }
            sum += iovs[i].iov_len;
        }
        if ((s->domain == AF_INET || s->domain == AF_INET6) && sum > MAX_UDP_PAYLOAD) {
            if (iovs != stack_iovs) kfree(iovs);
            return -EMSGSIZE;
        }
        if (mh.msg_iovlen == 1) {
            total = sock_send_internal(p, s, true, iovs[0].iov_base, iovs[0].iov_len,
                                       flags, dest_len ? dest_sa : NULL, dest_len);
        } else {
            uint8_t *kbuf = (uint8_t *)kmalloc(sum ? sum : 1);
            if (!kbuf) { if (iovs != stack_iovs) kfree(iovs); return -ENOMEM; }
            size_t off = 0;
            for (size_t i = 0; i < mh.msg_iovlen; i++) {
                if (iovs[i].iov_len && copy_from_user(kbuf + off, iovs[i].iov_base, iovs[i].iov_len) < 0) {
                    kfree(kbuf);
                    if (iovs != stack_iovs) kfree(iovs);
                    return -EFAULT;
                }
                off += iovs[i].iov_len;
            }
            total = sock_send_internal(p, s, false, (uint64_t)(uintptr_t)kbuf, sum,
                                       flags, dest_len ? dest_sa : NULL, dest_len);
            kfree(kbuf);
        }
    } else {
        for (size_t i = 0; i < mh.msg_iovlen; i++) {
            if (iovs[i].iov_len == 0) continue;
            ssize_t r = stream_write_ex(s, true, iovs[i].iov_base, iovs[i].iov_len, flags);
            if (r < 0) {
                if (total == 0) total = r;
                break;
            }
            total += r;
            if ((size_t)r < iovs[i].iov_len) break;
        }
        if (total == 0 && mh.msg_iovlen > 0) {
            /* All iovecs had 0 length: still validate connected/shut_wr */
            ssize_t r = stream_write_ex(s, true, 0, 0, flags);
            if (r < 0) total = r;
        }
    }

    if (iovs != stack_iovs) kfree(iovs);
    if (total == -EPIPE && !(flags & MSG_NOSIGNAL)) {
        proc_send_signal(p, SIGPIPE);
    }
    return total;
}

static ssize_t do_recvmsg_one(ksocket_t *s, vaddr_t umh, uint32_t flags) {
    if (flags & MSG_OOB) return -EINVAL;
    if (flags & MSG_ERRQUEUE) return -EAGAIN;

    struct linux_msghdr mh;
    if (copy_from_user(&mh, umh, sizeof(mh)) < 0) return -EFAULT;
    if (mh.msg_iovlen > 1024) return -EMSGSIZE;
    if (mh.msg_name && (int32_t)mh.msg_namelen < 0) return -EINVAL;

    struct sock_iovec stack_iovs[16];
    struct sock_iovec *iovs = NULL;
    if (mh.msg_iovlen > 0) {
        iovs = (mh.msg_iovlen <= 16)
               ? stack_iovs
               : (struct sock_iovec *)kmalloc(mh.msg_iovlen * sizeof(struct sock_iovec));
        if (!iovs) return -ENOMEM;
        if (copy_from_user(iovs, mh.msg_iov, mh.msg_iovlen * sizeof(struct sock_iovec)) < 0) {
            if (iovs != stack_iovs) kfree(iovs);
            return -EFAULT;
        }
    }

    ssize_t total = 0;
    uint32_t out_flags = 0;
    kdgram_meta_t meta;
    uint32_t dglen = 0;
    bool has_meta = false;

    if (sock_is_dgram_mode(s)) {
        size_t sum = 0;
        for (size_t i = 0; i < mh.msg_iovlen; i++) sum += iovs[i].iov_len;
        if (mh.msg_iovlen <= 1) {
            vaddr_t base = (mh.msg_iovlen == 1) ? iovs[0].iov_base : 0;
            size_t  blen = (mh.msg_iovlen == 1) ? iovs[0].iov_len  : 0;
            total = dgram_dequeue(s, true, base, blen, flags,
                                  mh.msg_name ? &meta : NULL, &dglen);
            if (total >= 0) {
                has_meta = (mh.msg_name != 0);
                if (dglen > blen) out_flags |= MSG_TRUNC;
            }
        } else {
            size_t cap = MIN(sum, (size_t)SOCK_DGRAM_BUF_CAP);
            uint8_t *kbuf = (uint8_t *)kmalloc(cap ? cap : 1);
            if (!kbuf) { if (iovs && iovs != stack_iovs) kfree(iovs); return -ENOMEM; }
            ssize_t r = dgram_dequeue(s, false, (uint64_t)(uintptr_t)kbuf, cap,
                                      flags & ~MSG_TRUNC,
                                      mh.msg_name ? &meta : NULL, &dglen);
            if (r >= 0) {
                has_meta = (mh.msg_name != 0);
                size_t rem = (size_t)r, off = 0;
                for (size_t i = 0; i < mh.msg_iovlen && rem > 0; i++) {
                    size_t ch = MIN(rem, iovs[i].iov_len);
                    if (ch && copy_to_user(iovs[i].iov_base, kbuf + off, ch) < 0) {
                        kfree(kbuf);
                        if (iovs && iovs != stack_iovs) kfree(iovs);
                        return -EFAULT;
                    }
                    off += ch;
                    rem -= ch;
                }
                if (dglen > cap) out_flags |= MSG_TRUNC;
                total = (flags & MSG_TRUNC) ? (ssize_t)dglen : r;
            } else {
                total = r;
            }
            kfree(kbuf);
        }
    } else {
        for (size_t i = 0; i < mh.msg_iovlen; i++) {
            if (iovs[i].iov_len == 0) continue;
            ssize_t r = stream_read_ex(s, true, iovs[i].iov_base, iovs[i].iov_len,
                                       (total > 0) ? (flags | MSG_DONTWAIT) : flags);
            if (r < 0) {
                if (total == 0) total = r;
                break;
            }
            if (r == 0) break;
            total += r;
            if ((size_t)r < iovs[i].iov_len || (flags & MSG_PEEK)) break;
        }
    }

    if (iovs && iovs != stack_iovs) kfree(iovs);
    if (total < 0) return total;

    if (mh.msg_name && mh.msg_namelen > 0) {
        if (has_meta) {
            uint8_t sa[112];
            int slen = format_dgram_src(s, &meta, sa);
            size_t cpy = MIN((size_t)mh.msg_namelen, (size_t)slen);
            if (cpy > 0 && copy_to_user(mh.msg_name, sa, cpy) < 0) return -EFAULT;
            mh.msg_namelen = (uint32_t)slen;
        } else {
            mh.msg_namelen = 0;
        }
    }
    mh.msg_controllen = 0;
    mh.msg_flags = out_flags;
    if (copy_to_user(umh, &mh, sizeof(mh)) < 0) return -EFAULT;
    return total;
}

static ksocket_t *sock_find_inet_listener(int domain, int type, uint16_t port, bool is_v4) {
    for (int i = 0; i <= g_max_sock_slot; i++) {
        ksocket_t *cand = g_socks[i];
        if (!cand || cand->closed || !cand->listening || cand->type != type) continue;
        if (cand->local_port != port) continue;
        if (domain == AF_INET) {
            if (cand->domain == AF_INET || (cand->domain == AF_INET6 && !cand->v6only)) {
                return cand;
            }
        } else {
            if (cand->domain == AF_INET6 || (is_v4 && cand->domain == AF_INET)) {
                return cand;
            }
        }
    }
    return NULL;
}

static inline bool sock_listener_matches(const ksocket_t *srv, int srv_slot,
                                         int domain, int type, uint16_t port, bool is_v4) {
    if (srv_slot < 0 || srv_slot >= MAX_SOCKETS || g_socks[srv_slot] != srv) return false;
    if (srv->closed || !srv->listening || srv->local_port != port || srv->type != type) return false;
    if (domain == AF_INET) {
        return srv->domain == AF_INET || (srv->domain == AF_INET6 && !srv->v6only);
    }
    return srv->domain == AF_INET6 || (is_v4 && srv->domain == AF_INET);
}

static int sock_connect_wait_listener(proc_t *p, ksocket_t *s, int domain,
                                      uint16_t port, bool is_v4, ksocket_t **srv_out) {
    *srv_out = NULL;
    uint64_t retry_dl = 0;
    int cleanup_yields = 0;
    int max_tries = (g_smp_online_cpus > 1U) ? 160 : 64;

    for (int tries = 0; tries < max_tries; tries++) {
        ksocket_t *srv = sock_find_inet_listener(domain, s->type, port, is_v4);
        if (!srv) {
            bool other_runnable = sched_has_other_runnable(p);
            bool other_running = (g_smp_online_cpus > 1U) &&
                (__atomic_load_n(&g_cpus[cpu_id() ^ 1].current, __ATOMIC_ACQUIRE) != NULL);
            if (s->nonblock || (!other_runnable && !other_running)) {
                return -ECONNREFUSED;
            }
            if (proc_has_deliverable_signal(p)) return -EINTR;
            uint64_t now = arch_time_ns();
            if (!retry_dl) retry_dl = now + 300000000ULL; /* 300 ms */
            if (now >= retry_dl) return -ECONNREFUSED;
            if (other_runnable) {
                sched_yield();
            } else {
                sched_sleep(&g_socks, 2000000ULL);
            }
            continue;
        }

        /* If the listener owner is currently runnable (e.g. tearing down an old session
         * or cycling its listen socket before re-entering accept/select), yield briefly.
         * If it closes/replaces the listener during yield, retry lookup instead of failing. */
        if (!s->nonblock && srv->accept_cnt == 0 &&
            srv->listener_pid > 0 && srv->listener_pid != p->pid &&
            cleanup_yields < 16) {
            int srv_slot = srv->slot;
            pid_t srv_pid = srv->listener_pid;
            bool listener_changed = false;
            while (cleanup_yields < 16) {
                proc_t *sp = proc_find(srv_pid);
                if (!sp || (sp->state != PROC_RUNNABLE &&
                            !(g_smp_online_cpus > 1U && sp->state == PROC_RUNNING))) break;
                if (proc_has_deliverable_signal(p)) return -EINTR;
                uint64_t now = arch_time_ns();
                if (!retry_dl) retry_dl = now + 300000000ULL;
                if (now >= retry_dl) break;
                cleanup_yields++;
                if (sp->state == PROC_RUNNABLE) {
                    sched_yield();
                } else {
                    sched_sleep(&g_socks, 1000000ULL);
                }
                if (!sock_listener_matches(srv, srv_slot, domain, s->type, port, is_v4)) {
                    listener_changed = true;
                    break;
                }
                if (srv->accept_cnt != 0) break;
            }
            if (listener_changed ||
                !sock_listener_matches(srv, srv_slot, domain, s->type, port, is_v4)) {
                continue;
            }
        }

        if (!srv->accept_q || srv->accept_cnt >= ACCEPT_Q_CAP) {
            return -ECONNREFUSED;
        }
        *srv_out = srv;
        return 0;
    }
    return -ECONNREFUSED;
}

int64_t sys_net_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5, bool *handled) {
    proc_t *p = proc_current();
    *handled = true;

    switch (nr) {
    case SYS_socket: {
        int domain = (int)(int32_t)a0;
        int type   = (int)(int32_t)a1;
        int proto  = (int)(int32_t)a2;
        if (domain != AF_UNIX && domain != AF_INET && domain != AF_INET6 && domain != AF_NETLINK) {
            return -EAFNOSUPPORT;
        }
        if (type & ~(0xF | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
        int stype = type & 0xF;
        if (stype != SOCK_STREAM && stype != SOCK_DGRAM && stype != SOCK_RAW && stype != SOCK_SEQPACKET) {
            return -EINVAL;
        }
        if (domain == AF_INET || domain == AF_INET6) {
            if (stype == SOCK_STREAM) {
                if (proto != 0 && proto != IPPROTO_TCP) return -EPROTONOSUPPORT;
                if (proto == 0) proto = IPPROTO_TCP;
            } else if (stype == SOCK_DGRAM) {
                if (proto != 0 && proto != IPPROTO_UDP) return -EPROTONOSUPPORT;
                if (proto == 0) proto = IPPROTO_UDP;
            } else if (stype == SOCK_RAW) {
                if (proto == 0) return -EPROTONOSUPPORT;
                if (p->euid != 0) return -EPERM;
            } else {
                return -ESOCKTNOSUPPORT;
            }
        } else if (domain == AF_UNIX) {
            if (stype == SOCK_RAW) return -ESOCKTNOSUPPORT;
            if (proto != 0) return -EPROTONOSUPPORT;
        } else if (domain == AF_NETLINK) {
            if (stype != SOCK_RAW && stype != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
        }

        ksocket_t *s = sock_alloc(domain, type, proto, (type & SOCK_NONBLOCK) != 0);
        if (!s) return -ENOMEM;
        int fd = install_sock_fd(p, s, (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
        if (fd < 0) ksocket_close(s);
        return fd;
    }

    case SYS_socketpair: {
        int domain = (int)(int32_t)a0;
        int type   = (int)(int32_t)a1;
        int proto  = (int)(int32_t)a2;
        if (domain != AF_UNIX && domain != AF_INET && domain != AF_INET6) return -EAFNOSUPPORT;
        if (type & ~(0xF | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
        int stype = type & 0xF;
        if (stype != SOCK_STREAM && stype != SOCK_DGRAM && stype != SOCK_SEQPACKET && stype != SOCK_RAW) {
            return -EINVAL;
        }
        if (domain == AF_INET || domain == AF_INET6) {
            if (stype == SOCK_STREAM && proto != 0 && proto != IPPROTO_TCP) return -EPROTONOSUPPORT;
            if (stype == SOCK_DGRAM && proto != 0 && proto != IPPROTO_UDP) return -EPROTONOSUPPORT;
            if (stype == SOCK_RAW && proto == 0) return -EPROTONOSUPPORT;
            return -EOPNOTSUPP;
        }
        if (stype == SOCK_RAW) return -ESOCKTNOSUPPORT;
        if (proto != 0) return -EPROTONOSUPPORT;

        ksocket_t *s0 = sock_alloc(domain, type, 0, (type & SOCK_NONBLOCK) != 0);
        ksocket_t *s1 = sock_alloc(domain, type, 0, (type & SOCK_NONBLOCK) != 0);
        if (!s0 || !s1) {
            if (s0) ksocket_close(s0);
            if (s1) ksocket_close(s1);
            return -ENOMEM;
        }
        s0->peer = s1; s0->connected = true;
        s1->peer = s0; s1->connected = true;
        uint32_t ffl = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
        int fds[2];
        fds[0] = install_sock_fd(p, s0, ffl);
        fds[1] = install_sock_fd(p, s1, ffl);
        if (fds[0] < 0 || fds[1] < 0) {
            if (fds[0] >= 0) fd_close(p->fdt, fds[0]); else ksocket_close(s0);
            if (fds[1] >= 0) fd_close(p->fdt, fds[1]); else ksocket_close(s1);
            return -EMFILE;
        }
        if (copy_to_user(a3, fds, sizeof(fds)) < 0) {
            fd_close(p->fdt, fds[0]);
            fd_close(p->fdt, fds[1]);
            return -EFAULT;
        }
        return 0;
    }

    case SYS_bind: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        ksocket_t *s = f->sock;
        if (s->bound) return -EINVAL;
        int salen = (int)(int32_t)a2;
        if (salen < 2 || salen > 128) return -EINVAL;
        uint8_t sa[128];
        memset(sa, 0, sizeof(sa));
        if (copy_from_user(sa, a1, (size_t)salen) < 0) return -EFAULT;
        uint16_t fam = *(uint16_t *)sa;

        if (s->domain == AF_INET) {
            if (salen < 16) return -EINVAL;
            if (fam != AF_INET && fam != AF_UNSPEC) return -EAFNOSUPPORT;
            uint32_t ip4 = 0;
            memcpy(&ip4, sa + 4, 4);
            if (ip4 != 0 && sa[4] != 127) return -EADDRNOTAVAIL;
            uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
            if (port > 0 && port < 1024 && p->euid != 0) return -EACCES;
            if (port > 0) {
                for (int i = 0; i <= g_max_sock_slot; i++) {
                    ksocket_t *c = g_socks[i];
                    if (!c || c == s || c->closed || !c->bound || c->type != s->type) continue;
                    if (c->local_port != port) continue;
                    if (c->domain == AF_INET || (c->domain == AF_INET6 && !c->v6only)) {
                        if (!(c->reuseaddr && s->reuseaddr) && !(c->reuseport && s->reuseport)) {
                            return -EADDRINUSE;
                        }
                    }
                }
            } else {
                port = alloc_ephemeral_port(s->type);
            }
            s->local_port = port;
            s->local_ip = ip4;
            s->local_is_v4 = true;
            s->bound = true;
            if (s->type == SOCK_DGRAM) g_udp_table_gen++;
        } else if (s->domain == AF_INET6) {
            if (salen < 28) return -EINVAL;
            if (fam != AF_INET6) return -EAFNOSUPPORT;
            uint32_t v4 = 0;
            bool is_v4 = ip6_is_v4mapped(sa + 8, &v4);
            bool is_local = ip6_is_zero(sa + 8) || ip6_is_loopback(sa + 8) ||
                            (is_v4 && (v4 == 0 || sa[20] == 127));
            if (!is_local) return -EADDRNOTAVAIL;
            uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
            if (port > 0 && port < 1024 && p->euid != 0) return -EACCES;
            if (port > 0) {
                for (int i = 0; i <= g_max_sock_slot; i++) {
                    ksocket_t *c = g_socks[i];
                    if (!c || c == s || c->closed || !c->bound || c->type != s->type) continue;
                    if (c->local_port != port) continue;
                    if (c->domain == AF_INET6 || (c->domain == AF_INET && !s->v6only)) {
                        if (!(c->reuseaddr && s->reuseaddr) && !(c->reuseport && s->reuseport)) {
                            return -EADDRINUSE;
                        }
                    }
                }
            } else {
                port = alloc_ephemeral_port(s->type);
            }
            s->local_port = port;
            memcpy(s->local_ip6, sa + 8, 16);
            s->local_is_v4 = is_v4;
            if (is_v4) s->local_ip = v4;
            s->bound = true;
            if (s->type == SOCK_DGRAM) g_udp_table_gen++;
        } else if (s->domain == AF_UNIX) {
            if (fam != AF_UNIX) return -EINVAL;
            if (salen == 2) {
                s->unix_path[0] = '\0';
                s->unix_path[1] = 'a';
                s->unix_path[2] = (char)('0' + (s->slot % 10));
                s->unix_path[3] = (char)('0' + ((s->slot / 10) % 10));
                s->unix_path[4] = '\0';
                s->unix_path_len = 4;
                s->bound = true;
            } else if (sa[2] == '\0') {
                size_t plen = MIN((size_t)(salen - 2), sizeof(s->unix_path));
                for (int i = 0; i <= g_max_sock_slot; i++) {
                    ksocket_t *c = g_socks[i];
                    if (c && c != s && !c->closed && c->bound && c->domain == AF_UNIX &&
                        c->unix_path_len == plen && memcmp(c->unix_path, sa + 2, plen) == 0) {
                        return -EADDRINUSE;
                    }
                }
                memcpy(s->unix_path, sa + 2, plen);
                s->unix_path_len = plen;
                s->bound = true;
            } else {
                char upath[108];
                size_t plen = MIN((size_t)(salen - 2), sizeof(upath) - 1);
                memcpy(upath, sa + 2, plen);
                upath[plen] = '\0';
                vnode_t *exist = NULL;
                int lrc = vfs_lookup_path(p->cwd, upath, false, &exist, NULL);
                if (lrc == 0) {
                    vnode_unref(exist);
                    return -EADDRINUSE;
                }
                if (lrc == -ENOTDIR) return -ENOTDIR;
                vnode_t *parent = NULL;
                char leaf[MAX_NAME + 1];
                char pdir[MAX_PATH];
                int rc = vfs_lookup_parent(p->cwd, upath, &parent, leaf, pdir);
                if (rc < 0) return rc;
                if (!S_ISDIR(parent->mode)) { vnode_unref(parent); return -ENOTDIR; }
                if (!parent->ops || !parent->ops->create) { vnode_unref(parent); return -EROFS; }
                vnode_t *sv = NULL;
                mode_t perm = (mode_t)(0777 & ~p->umask);
                rc = parent->ops->create(parent, leaf, perm, &sv);
                vnode_unref(parent);
                if (rc < 0) return rc;
                if (sv) {
                    sv->mode = S_IFSOCK | perm;
                    sv->uid = p->fsuid;
                    sv->gid = p->fsgid;
                    vnode_unref(sv);
                }
                char norm[MAX_PATH];
                if (vfs_normalize_path(p->cwd, upath, norm, sizeof(norm)) == 0) {
                    strncpy(s->unix_path, norm, sizeof(s->unix_path) - 1);
                } else {
                    strncpy(s->unix_path, upath, sizeof(s->unix_path) - 1);
                }
                s->unix_path[sizeof(s->unix_path) - 1] = '\0';
                s->unix_path_len = strlen(s->unix_path);
                s->bound = true;
            }
        } else {
            s->bound = true;
        }
        return 0;
    }

    case SYS_listen: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        if (f->sock->type == SOCK_DGRAM || f->sock->type == SOCK_RAW) return -EOPNOTSUPP;
        if ((f->sock->domain == AF_INET || f->sock->domain == AF_INET6) && !f->sock->bound) {
            sock_autobind_inet(f->sock);
        }
        if (!f->sock->accept_q) {
            f->sock->accept_q = (ksocket_t **)kzalloc(sizeof(ksocket_t *) * ACCEPT_Q_CAP);
            if (!f->sock->accept_q) return -ENOMEM;
        }
        f->sock->listening = true;
        f->sock->listener_pid = p->pid;
        sched_wake(&g_socks);
        return 0;
    }

    case SYS_connect: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        ksocket_t *s = f->sock;
        int salen = (int)(int32_t)a2;
        if (salen < 2 || salen > 128) return -EINVAL;
        uint8_t sa[128];
        memset(sa, 0, sizeof(sa));
        if (copy_from_user(sa, a1, (size_t)salen) < 0) return -EFAULT;
        uint16_t fam = *(uint16_t *)sa;

        /* AF_UNSPEC dissolves UDP association */
        if (fam == AF_UNSPEC) {
            if (s->type == SOCK_DGRAM) {
                s->connected = false;
                s->peer = NULL;
                s->peer_port = 0;
                s->peer_ip = 0;
                memset(s->peer_ip6, 0, 16);
                s->peer_unix_len = 0;
                g_udp_table_gen++;
                return 0;
            }
            return -EAFNOSUPPORT;
        }

        if (fam != (uint16_t)s->domain) return -EAFNOSUPPORT;

        if (s->domain == AF_INET) {
            if (salen < 16) return -EINVAL;
            uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
            uint32_t ip4 = 0;
            memcpy(&ip4, sa + 4, 4);
            if (ip4 == 0) ip4 = ip4_loopback_be();

            if (s->type == SOCK_DGRAM) {
                s->peer_port = port;
                s->peer_ip = ip4;
                s->peer_is_v4 = true;
                sock_autobind_inet(s);
                s->peer = NULL; /* Dynamic 4-tuple/wildcard routing */
                s->connected = true;
                g_udp_table_gen++;
                return 0;
            }
            if (s->connected) return -EISCONN;

            ksocket_t *srv = NULL;
            int wrc = sock_connect_wait_listener(p, s, AF_INET, port, true, &srv);
            if (wrc < 0) return wrc;

            sock_autobind_inet(s);
            ksocket_t *srv_side = sock_alloc(srv->domain, srv->type, srv->protocol, false);
            if (!srv_side) return -ENOMEM;
            srv_side->cred_pid = srv->cred_pid;
            srv_side->cred_uid = srv->cred_uid;
            srv_side->cred_gid = srv->cred_gid;
            srv_side->bound = true;
            srv_side->local_port = srv->local_port;
            srv_side->local_ip = ip4;
            srv_side->local_is_v4 = true;
            if (srv_side->domain == AF_INET6) {
                ip6_set_v4mapped(srv_side->local_ip6, ip4);
                ip6_set_v4mapped(srv_side->peer_ip6, s->local_ip);
            }
            srv_side->peer_port = s->local_port;
            srv_side->peer_ip = s->local_ip;
            srv_side->peer_is_v4 = true;
            srv_side->peer = s;
            srv_side->connected = true;

            s->peer_port = port;
            s->peer_ip = ip4;
            s->peer_is_v4 = true;
            s->peer = srv_side;
            s->connected = true;

            srv->accept_q[srv->accept_cnt++] = srv_side;
            sched_wake(srv);
            return 0;
        }

        if (s->domain == AF_INET6) {
            if (salen < 28) return -EINVAL;
            uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
            uint32_t v4 = 0;
            bool is_v4 = ip6_is_v4mapped(sa + 8, &v4);
            uint8_t dip6[16];
            memcpy(dip6, sa + 8, 16);
            if (ip6_is_zero(dip6)) ip6_set_loopback(dip6);

            if (s->type == SOCK_DGRAM) {
                s->peer_port = port;
                memcpy(s->peer_ip6, dip6, 16);
                s->peer_is_v4 = is_v4;
                s->peer_ip = is_v4 ? (v4 ? v4 : ip4_loopback_be()) : ip4_loopback_be();
                sock_autobind_inet(s);
                s->peer = NULL;
                s->connected = true;
                g_udp_table_gen++;
                return 0;
            }
            if (s->connected) return -EISCONN;

            ksocket_t *srv = NULL;
            int wrc = sock_connect_wait_listener(p, s, AF_INET6, port, is_v4, &srv);
            if (wrc < 0) return wrc;

            s->peer_is_v4 = is_v4;
            sock_autobind_inet(s);
            ksocket_t *srv_side = sock_alloc(srv->domain, srv->type, srv->protocol, false);
            if (!srv_side) return -ENOMEM;
            srv_side->cred_pid = srv->cred_pid;
            srv_side->cred_uid = srv->cred_uid;
            srv_side->cred_gid = srv->cred_gid;
            srv_side->bound = true;
            srv_side->local_port = srv->local_port;
            srv_side->local_ip = is_v4 ? (v4 ? v4 : ip4_loopback_be()) : ip4_loopback_be();
            memcpy(srv_side->local_ip6, dip6, 16);
            srv_side->local_is_v4 = is_v4;
            srv_side->peer_port = s->local_port;
            srv_side->peer_ip = s->local_ip ? s->local_ip : ip4_loopback_be();
            memcpy(srv_side->peer_ip6, s->local_ip6, 16);
            srv_side->peer_is_v4 = is_v4;
            srv_side->peer = s;
            srv_side->connected = true;

            s->peer_port = port;
            memcpy(s->peer_ip6, dip6, 16);
            s->peer_ip = srv_side->local_ip;
            s->peer = srv_side;
            s->connected = true;

            srv->accept_q[srv->accept_cnt++] = srv_side;
            sched_wake(srv);
            return 0;
        }

        if (s->domain == AF_UNIX) {
            if (salen <= 2) return -EINVAL;
            if (s->type != SOCK_DGRAM && s->connected) return -EISCONN;
            ksocket_t *srv = NULL;
            char norm[MAX_PATH];
            norm[0] = '\0';
            if (sa[2] == '\0') {
                size_t plen = MIN((size_t)(salen - 2), sizeof(s->unix_path));
                srv = unix_lookup_bound(s->type, s->type != SOCK_DGRAM, (const char *)(sa + 2), plen, NULL);
                if (srv && s->type == SOCK_DGRAM) {
                    memcpy(s->peer_unix_path, sa + 2, plen);
                    s->peer_unix_len = plen;
                }
            } else {
                char upath[108];
                size_t plen = MIN((size_t)(salen - 2), sizeof(upath) - 1);
                memcpy(upath, sa + 2, plen);
                upath[plen] = '\0';
                if (vfs_normalize_path(p->cwd, upath, norm, sizeof(norm)) < 0) {
                    strncpy(norm, upath, sizeof(norm) - 1);
                    norm[sizeof(norm) - 1] = '\0';
                }
                srv = unix_lookup_bound(s->type, s->type != SOCK_DGRAM, upath, strlen(upath), norm);
                if (srv && s->type == SOCK_DGRAM) {
                    strncpy(s->peer_unix_path, norm, sizeof(s->peer_unix_path) - 1);
                    s->peer_unix_path[sizeof(s->peer_unix_path) - 1] = '\0';
                    s->peer_unix_len = strlen(s->peer_unix_path);
                }
            }
            if (!srv) return -ECONNREFUSED;
            if (s->type == SOCK_DGRAM) {
                s->connected = true;
                return 0;
            }
            if (!srv->accept_q || srv->accept_cnt >= ACCEPT_Q_CAP) return -ECONNREFUSED;
            ksocket_t *srv_side = sock_alloc(srv->domain, srv->type, srv->protocol, false);
            if (!srv_side) return -ENOMEM;
            srv_side->cred_pid = srv->cred_pid;
            srv_side->cred_uid = srv->cred_uid;
            srv_side->cred_gid = srv->cred_gid;
            memcpy(srv_side->unix_path, srv->unix_path, sizeof(srv_side->unix_path));
            srv_side->unix_path_len = srv->unix_path_len;
            srv_side->bound = srv->bound;
            srv_side->peer = s;
            srv_side->connected = true;
            s->peer = srv_side;
            s->connected = true;
            srv->accept_q[srv->accept_cnt++] = srv_side;
            sched_wake(srv);
            return 0;
        }

        return -EOPNOTSUPP;
    }

    case SYS_accept:
    case SYS_accept4: {
        if (nr == SYS_accept4 && (a3 & ~(uint64_t)(SOCK_NONBLOCK | SOCK_CLOEXEC))) {
            return -EINVAL;
        }
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        ksocket_t *srv = f->sock;
        if (srv->type == SOCK_DGRAM || srv->type == SOCK_RAW) return -EOPNOTSUPP;
        if (!srv->listening || !srv->accept_q) return -EINVAL;
        srv->listener_pid = p->pid;
        uint32_t ulen = 0;
        if (a1) {
            if (!a2) return -EFAULT;
            if (copy_from_user(&ulen, a2, sizeof(ulen)) < 0) return -EFAULT;
            if ((int32_t)ulen < 0) return -EINVAL;
        }
        while (srv->accept_cnt == 0) {
            if (srv->closed) return -EINVAL;
            if (srv->nonblock) return -EAGAIN;
            if (proc_has_deliverable_signal(p)) return -ERESTARTSYS;
            sched_sleep(srv, 0);
        }
        ksocket_t *conn = srv->accept_q[0];
        for (int i = 1; i < srv->accept_cnt; i++) srv->accept_q[i - 1] = srv->accept_q[i];
        srv->accept_cnt--;
        if (nr == SYS_accept4 && (a3 & SOCK_NONBLOCK)) {
            ksocket_set_nonblock(conn, true);
        }
        if (a1) {
            uint8_t sa[112];
            uint32_t slen = 0;
            if (conn->domain == AF_INET || conn->domain == AF_INET6) {
                slen = format_inet_addr(conn->domain, conn->peer_port, conn->peer_ip,
                                        conn->peer_ip6, conn->peer_is_v4, true, sa);
            } else if (conn->domain == AF_UNIX) {
                memset(sa, 0, sizeof(sa));
                *(uint16_t *)sa = AF_UNIX;
                slen = 2;
                if (conn->peer && conn->peer->bound && conn->peer->unix_path_len > 0) {
                    size_t pl = MIN(conn->peer->unix_path_len, sizeof(sa) - 3);
                    memcpy(sa + 2, conn->peer->unix_path, pl);
                    slen = (uint32_t)(2 + pl + (conn->peer->unix_path[0] == '\0' ? 0 : 1));
                }
            }
            size_t cpy = MIN((size_t)ulen, (size_t)slen);
            if ((cpy > 0 && copy_to_user(a1, sa, cpy) < 0) ||
                copy_to_user(a2, &slen, sizeof(slen)) < 0) {
                ksocket_close(conn);
                return -EFAULT;
            }
        }
        uint32_t fl = (nr == SYS_accept4 && (a3 & SOCK_CLOEXEC)) ? FD_CLOEXEC : 0;
        int nfd = install_sock_fd(p, conn, fl);
        if (nfd < 0) ksocket_close(conn);
        return nfd;
    }

    case SYS_sendto: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        ksocket_t *s = f->sock;
        uint32_t flags = (uint32_t)a3;
        size_t len = (size_t)a2;
        if ((ssize_t)len < 0) return -EINVAL;

        uint8_t dest_sa[128];
        int dest_len = 0;
        if (a4) {
            int32_t dlen = (int32_t)a5;
            if (dlen < 0 || dlen > (int32_t)sizeof(dest_sa)) return -EINVAL;
            if (dlen > 0) {
                if (copy_from_user(dest_sa, a4, (size_t)dlen) < 0) return -EFAULT;
                dest_len = dlen;
            }
        } else if ((int32_t)a5 < 0) {
            return -EINVAL;
        }

        ssize_t r = sock_send_internal(p, s, true, a1, len, flags,
                                       dest_len ? dest_sa : NULL, dest_len);
        if (r == -EPIPE && !(flags & MSG_NOSIGNAL)) {
            proc_send_signal(p, SIGPIPE);
        }
        return r;
    }

    case SYS_recvfrom: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        ksocket_t *s = f->sock;
        uint32_t flags = (uint32_t)a3;
        size_t len = (size_t)a2;
        if ((ssize_t)len < 0) return -EINVAL;
        if (flags & MSG_OOB) return -EINVAL;
        if (flags & MSG_ERRQUEUE) return -EAGAIN;

        int32_t ulen = 0;
        if (a4) {
            if (!a5) return -EFAULT;
            if (copy_from_user(&ulen, a5, sizeof(ulen)) < 0) return -EFAULT;
            if (ulen < 0) return -EINVAL;
        }
        if (len > 0 && a1 == 0) return -EFAULT;

        ssize_t r;
        kdgram_meta_t meta;
        bool has_meta = false;
        if (sock_is_dgram_mode(s)) {
            r = dgram_dequeue(s, true, a1, len, flags, a4 ? &meta : NULL, NULL);
            if (r >= 0 && a4) has_meta = true;
        } else {
            r = stream_read_ex(s, true, a1, len, flags);
        }
        if (r < 0) return r;

        if (a4 && a5 && has_meta) {
            uint8_t sa[112];
            int slen = format_dgram_src(s, &meta, sa);
            size_t cpy = MIN((size_t)ulen, (size_t)slen);
            if (cpy > 0 && copy_to_user(a4, sa, cpy) < 0) return -EFAULT;
            uint32_t sl32 = (uint32_t)slen;
            if (copy_to_user(a5, &sl32, sizeof(sl32)) < 0) return -EFAULT;
        }
        return r;
    }

    case SYS_sendmsg: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        return do_sendmsg_one(p, f->sock, a1, (uint32_t)a2);
    }

    case SYS_recvmsg: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        return do_recvmsg_one(f->sock, a1, (uint32_t)a2);
    }

    case SYS_sendmmsg: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        uint32_t vlen = (uint32_t)a2;
        uint32_t flags = (uint32_t)a3;
        if (vlen > 1024) vlen = 1024;
        uint32_t sent = 0;
        for (uint32_t i = 0; i < vlen; i++) {
            vaddr_t entry = a1 + (vaddr_t)i * sizeof(struct linux_mmsghdr);
            ssize_t r = do_sendmsg_one(p, f->sock, entry, flags);
            if (r < 0) return sent > 0 ? (int64_t)sent : r;
            uint32_t mlen = (uint32_t)r;
            if (copy_to_user(entry + sizeof(struct linux_msghdr), &mlen, sizeof(mlen)) < 0) {
                return sent > 0 ? (int64_t)sent : -EFAULT;
            }
            sent++;
        }
        return (int64_t)sent;
    }

    case SYS_recvmmsg: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        uint32_t vlen = (uint32_t)a2;
        uint32_t flags = (uint32_t)a3;
        uint64_t saved_to = f->sock->rcvtimeo_ns;
        bool has_to = false;
        uint64_t deadline = 0;
        if (a4) {
            struct timespec ts;
            if (copy_from_user(&ts, a4, sizeof(ts)) < 0) return -EFAULT;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
            has_to = true;
            uint64_t dt = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            deadline = arch_time_ns() + dt;
        }
        if (vlen > 1024) vlen = 1024;
        if (vlen > 0 && !a1) {
            f->sock->rcvtimeo_ns = saved_to;
            return -EFAULT;
        }
        uint32_t recvd = 0;
        for (uint32_t i = 0; i < vlen; i++) {
            uint32_t cur_flags = flags;
            if (recvd > 0 && (flags & MSG_WAITFORONE)) cur_flags |= MSG_DONTWAIT;
            if (has_to) {
                uint64_t now = arch_time_ns();
                if (now >= deadline) {
                    if (i > 0) break;
                    cur_flags |= MSG_DONTWAIT;
                    f->sock->rcvtimeo_ns = 0;
                } else {
                    f->sock->rcvtimeo_ns = deadline - now;
                }
            }
            vaddr_t entry = a1 + (vaddr_t)i * sizeof(struct linux_mmsghdr);
            ssize_t r = do_recvmsg_one(f->sock, entry, cur_flags);
            if (r < 0) {
                f->sock->rcvtimeo_ns = saved_to;
                if (recvd > 0) return (int64_t)recvd;
                return r;
            }
            uint32_t mlen = (uint32_t)r;
            if (copy_to_user(entry + sizeof(struct linux_msghdr), &mlen, sizeof(mlen)) < 0) {
                f->sock->rcvtimeo_ns = saved_to;
                return recvd > 0 ? (int64_t)recvd : -EFAULT;
            }
            recvd++;
            if (r == 0) break;
        }
        f->sock->rcvtimeo_ns = saved_to;
        return (int64_t)recvd;
    }

    case SYS_getsockname:
    case SYS_getpeername: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        ksocket_t *s = f->sock;
        if (nr == SYS_getpeername && !s->connected) return -ENOTCONN;
        if (!a1 || !a2) return -EFAULT;
        int32_t ulen = 0;
        if (copy_from_user(&ulen, a2, sizeof(ulen)) < 0) return -EFAULT;
        if (ulen < 0) return -EINVAL;
        uint8_t sa[112];
        memset(sa, 0, sizeof(sa));
        uint32_t slen = 2;
        if (s->domain == AF_INET || s->domain == AF_INET6) {
            if (nr == SYS_getsockname) {
                slen = format_inet_addr(s->domain, s->local_port, s->local_ip,
                                        s->local_ip6, s->local_is_v4, s->connected, sa);
            } else {
                slen = format_inet_addr(s->domain, s->peer_port, s->peer_ip,
                                        s->peer_ip6, s->peer_is_v4, true, sa);
            }
        } else if (s->domain == AF_UNIX) {
            *(uint16_t *)sa = AF_UNIX;
            ksocket_t *src = (nr == SYS_getsockname) ? s : s->peer;
            if (src && src->bound && src->unix_path_len > 0) {
                size_t pl = MIN(src->unix_path_len, sizeof(sa) - 3);
                memcpy(sa + 2, src->unix_path, pl);
                slen = (uint32_t)(2 + pl + (src->unix_path[0] == '\0' ? 0 : 1));
            }
        } else if (s->domain == AF_NETLINK) {
            *(uint16_t *)sa = AF_NETLINK;
            uint32_t pid = (uint32_t)p->tgid;
            memcpy(sa + 4, &pid, 4);
            slen = 12;
        }
        size_t cpy = MIN((size_t)ulen, (size_t)slen);
        if (cpy > 0 && copy_to_user(a1, sa, cpy) < 0) return -EFAULT;
        if (copy_to_user(a2, &slen, sizeof(slen)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_setsockopt: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        ksocket_t *s = f->sock;
        int level = (int)(int32_t)a1, optname = (int)(int32_t)a2;
        int32_t optlen = (int32_t)a4;
        if (optlen < 0) return -EINVAL;

        if (level == SOL_SOCKET) {
            switch (optname) {
            case SO_REUSEADDR:
            case SO_REUSEPORT:
            case SO_DONTROUTE:
            case SO_BROADCAST:
            case SO_KEEPALIVE:
            case SO_OOBINLINE:
            case SO_PASSCRED:
            case SO_RCVLOWAT:
            case SO_SNDLOWAT: {
                if (optlen < 4) return -EINVAL;
                int32_t v = 0;
                if (copy_from_user(&v, a3, sizeof(v)) < 0) return -EFAULT;
                if (optname == SO_REUSEADDR) s->reuseaddr = (v != 0);
                if (optname == SO_REUSEPORT) s->reuseport = (v != 0);
                return 0;
            }
            case SO_SNDBUF:
            case SO_SNDBUFFORCE: {
                if (optlen < 4) return -EINVAL;
                int32_t v = 0;
                if (copy_from_user(&v, a3, sizeof(v)) < 0) return -EFAULT;
                if (v < 2048) v = 2048;
                if (v > (4 << 20)) v = (4 << 20);
                s->sndbuf = v * 2;
                return 0;
            }
            case SO_RCVBUF:
            case SO_RCVBUFFORCE: {
                if (optlen < 4) return -EINVAL;
                int32_t v = 0;
                if (copy_from_user(&v, a3, sizeof(v)) < 0) return -EFAULT;
                if (v < 2048) v = 2048;
                if (v > (4 << 20)) v = (4 << 20);
                s->rcvbuf = v * 2;
                return 0;
            }
            case SO_LINGER: {
                if (optlen < 8) return -EINVAL;
                uint8_t tmp[8];
                if (copy_from_user(tmp, a3, 8) < 0) return -EFAULT;
                return 0;
            }
            case SO_RCVTIMEO:
            case SO_SNDTIMEO: {
                if (optlen < (int32_t)sizeof(struct sock_timeval)) return -EINVAL;
                struct sock_timeval tv;
                if (copy_from_user(&tv, a3, sizeof(tv)) < 0) return -EFAULT;
                if (tv.tv_usec < 0 || tv.tv_usec >= 1000000LL) return -EDOM;
                uint64_t ns = (tv.tv_sec < 0) ? 0 :
                    ((uint64_t)tv.tv_sec * 1000000000ULL + (uint64_t)tv.tv_usec * 1000ULL);
                if (optname == SO_RCVTIMEO) s->rcvtimeo_ns = ns;
                else s->sndtimeo_ns = ns;
                return 0;
            }
            default:
                return -ENOPROTOOPT;
            }
        }
        if (level == IPPROTO_TCP) {
            if (s->type != SOCK_STREAM || (s->domain != AF_INET && s->domain != AF_INET6)) {
                return -EOPNOTSUPP;
            }
            if (optname == TCP_CONGESTION) {
                char alg[32];
                size_t cl = MIN((size_t)optlen, sizeof(alg) - 1);
                if (cl > 0 && copy_from_user(alg, a3, cl) < 0) return -EFAULT;
                return 0;
            }
            if (optlen < 4) return -EINVAL;
            int32_t v = 0;
            if (copy_from_user(&v, a3, sizeof(v)) < 0) return -EFAULT;
            switch (optname) {
            case TCP_NODELAY:      s->tcp_nodelay = (v != 0); return 0;
            case TCP_MAXSEG:       if (v < 88 || v > 65535) return -EINVAL; s->tcp_maxseg = v; return 0;
            case TCP_CORK:
            case TCP_KEEPIDLE:
            case TCP_KEEPINTVL:
            case TCP_KEEPCNT:
            case TCP_SYNCNT:
            case TCP_LINGER2:
            case TCP_DEFER_ACCEPT:
            case TCP_WINDOW_CLAMP:
            case TCP_QUICKACK:
            case TCP_USER_TIMEOUT: return 0;
            default:               return -ENOPROTOOPT;
            }
        }
        if (level == IPPROTO_IP) {
            if (s->domain != AF_INET && s->domain != AF_INET6) return -EOPNOTSUPP;
            uint8_t tmp[32];
            if (optlen > 0 && copy_from_user(tmp, a3, MIN((size_t)optlen, sizeof(tmp))) < 0) return -EFAULT;
            switch (optname) {
            case IP_TOS:
            case IP_TTL:
            case IP_HDRINCL:
            case IP_OPTIONS:
            case IP_PKTINFO:
            case IP_MTU_DISCOVER:
            case IP_RECVERR:
            case IP_RECVTTL:
            case IP_RECVTOS:
            case IP_MULTICAST_IF:
            case IP_MULTICAST_TTL:
            case IP_MULTICAST_LOOP: return 0;
            default:                return -ENOPROTOOPT;
            }
        }
        if (level == IPPROTO_IPV6) {
            if (s->domain != AF_INET6) return -EOPNOTSUPP;
            if (optlen < 4) return -EINVAL;
            int32_t v = 0;
            if (copy_from_user(&v, a3, sizeof(v)) < 0) return -EFAULT;
            switch (optname) {
            case IPV6_V6ONLY:
                s->v6only = (v != 0);
                if (s->type == SOCK_DGRAM) g_udp_table_gen++;
                return 0;
            case IPV6_ADDRFORM:
                if (v == AF_INET) {
                    s->domain = AF_INET;
                    if (s->type == SOCK_DGRAM) g_udp_table_gen++;
                    return 0;
                }
                return -EINVAL;
            case IPV6_CHECKSUM:
                if (v != -1 && (v < 0 || (v & 1) != 0)) return -EINVAL;
                s->ipv6_checksum = v;
                return 0;
            case IPV6_UNICAST_HOPS:
            case IPV6_MULTICAST_HOPS:
            case IPV6_MULTICAST_LOOP:
            case IPV6_MTU_DISCOVER:
            case IPV6_RECVERR:
            case IPV6_RECVPKTINFO:
            case IPV6_TCLASS:
                return 0;
            default:
                return -ENOPROTOOPT;
            }
        }
        return -ENOPROTOOPT;
    }

    case SYS_getsockopt: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        ksocket_t *s = f->sock;
        int level = (int)(int32_t)a1, optname = (int)(int32_t)a2;
        if (!a3 || !a4) return -EFAULT;
        int32_t optlen = 0;
        if (copy_from_user(&optlen, a4, sizeof(optlen)) < 0) return -EFAULT;
        if (optlen < 0) return -EINVAL;

        if (level == SOL_SOCKET) {
            if (optname == SO_PEERCRED) {
                struct linux_ucred cr;
                if (s->peer) {
                    cr.pid = s->peer->cred_pid;
                    cr.uid = s->peer->cred_uid;
                    cr.gid = s->peer->cred_gid;
                } else {
                    cr.pid = 0;
                    cr.uid = (uint32_t)-1;
                    cr.gid = (uint32_t)-1;
                }
                uint32_t sz = (uint32_t)MIN((size_t)optlen, sizeof(cr));
                if (sz > 0 && copy_to_user(a3, &cr, sz) < 0) return -EFAULT;
                if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
                return 0;
            }
            if (optname == SO_RCVTIMEO || optname == SO_SNDTIMEO) {
                uint64_t ns = (optname == SO_RCVTIMEO) ? s->rcvtimeo_ns : s->sndtimeo_ns;
                struct sock_timeval tv;
                tv.tv_sec = (int64_t)(ns / 1000000000ULL);
                tv.tv_usec = (int64_t)((ns % 1000000000ULL) / 1000ULL);
                uint32_t sz = (uint32_t)MIN((size_t)optlen, sizeof(tv));
                if (sz > 0 && copy_to_user(a3, &tv, sz) < 0) return -EFAULT;
                if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
                return 0;
            }
            int32_t val = 0;
            switch (optname) {
            case SO_REUSEADDR:  val = s->reuseaddr ? 1 : 0; break;
            case SO_REUSEPORT:  val = s->reuseport ? 1 : 0; break;
            case SO_TYPE:       val = s->type; break;
            case SO_ERROR:      val = 0; break;
            case SO_SNDBUF:     val = s->sndbuf; break;
            case SO_RCVBUF:     val = s->rcvbuf; break;
            case SO_ACCEPTCONN: val = s->listening ? 1 : 0; break;
            case SO_PROTOCOL:   val = s->protocol; break;
            case SO_DOMAIN:     val = s->domain; break;
            case SO_KEEPALIVE:  val = 0; break;
            case SO_DONTROUTE:  val = 0; break;
            case SO_BROADCAST:  val = 0; break;
            default:            return -ENOPROTOOPT;
            }
            uint32_t sz = (uint32_t)MIN((size_t)optlen, sizeof(val));
            if (sz > 0 && copy_to_user(a3, &val, sz) < 0) return -EFAULT;
            if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
            return 0;
        }
        if (level == IPPROTO_TCP) {
            if (s->type != SOCK_STREAM || (s->domain != AF_INET && s->domain != AF_INET6)) {
                return -EOPNOTSUPP;
            }
            if (optname == TCP_INFO) {
                uint8_t info[256];
                memset(info, 0, sizeof(info));
                info[0] = 1; /* TCP_ESTABLISHED */
                uint32_t mss = (uint32_t)s->tcp_maxseg;
                uint32_t rtt = 20, rttvar = 5, cwnd = 10;
                memcpy(info + 44, &mss, 4);    /* tcpi_snd_mss */
                memcpy(info + 48, &mss, 4);    /* tcpi_rcv_mss */
                memcpy(info + 68, &rtt, 4);    /* tcpi_rtt */
                memcpy(info + 72, &rttvar, 4); /* tcpi_rttvar */
                memcpy(info + 80, &cwnd, 4);   /* tcpi_snd_cwnd */
                uint32_t sz = (uint32_t)MIN((size_t)optlen, sizeof(info));
                if (sz > 0 && copy_to_user(a3, info, sz) < 0) return -EFAULT;
                if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
                return 0;
            }
            if (optname == TCP_CONGESTION) {
                const char *alg = "cubic";
                uint32_t sz = (uint32_t)MIN((size_t)optlen, (size_t)6);
                if (sz > 0 && copy_to_user(a3, alg, sz) < 0) return -EFAULT;
                if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
                return 0;
            }
            int32_t val = 0;
            switch (optname) {
            case TCP_NODELAY: val = s->tcp_nodelay ? 1 : 0; break;
            case TCP_MAXSEG:  val = s->tcp_maxseg; break;
            case TCP_CORK:    val = 0; break;
            default:          return -ENOPROTOOPT;
            }
            uint32_t sz = (uint32_t)MIN((size_t)optlen, sizeof(val));
            if (sz > 0 && copy_to_user(a3, &val, sz) < 0) return -EFAULT;
            if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
            return 0;
        }
        if (level == IPPROTO_IP) {
            if (s->domain != AF_INET && s->domain != AF_INET6) return -EOPNOTSUPP;
            int32_t val = 0;
            switch (optname) {
            case IP_MTU: val = 65535; break;
            case IP_TTL: val = 64; break;
            case IP_TOS: val = 0; break;
            default:     return -ENOPROTOOPT;
            }
            uint32_t sz = (uint32_t)MIN((size_t)optlen, sizeof(val));
            if (sz > 0 && copy_to_user(a3, &val, sz) < 0) return -EFAULT;
            if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
            return 0;
        }
        if (level == IPPROTO_IPV6) {
            if (s->domain != AF_INET6) return -EOPNOTSUPP;
            int32_t val = 0;
            switch (optname) {
            case IPV6_V6ONLY:       val = s->v6only ? 1 : 0; break;
            case IPV6_CHECKSUM:     val = s->ipv6_checksum; break;
            case IPV6_MTU:          val = 65535; break;
            case IPV6_UNICAST_HOPS: val = 64; break;
            default:                return -ENOPROTOOPT;
            }
            uint32_t sz = (uint32_t)MIN((size_t)optlen, sizeof(val));
            if (sz > 0 && copy_to_user(a3, &val, sz) < 0) return -EFAULT;
            if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
            return 0;
        }
        return -EOPNOTSUPP;
    }

    case SYS_shutdown: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        int how = (int)(int32_t)a1;
        if (how < 0 || how > 2) return -EINVAL;
        if (!f->sock->connected) return -ENOTCONN;
        if (how == 0 || how == 2) {
            f->sock->shut_rd = true;
            sched_wake(f->sock);
        }
        if (how == 1 || how == 2) {
            f->sock->shut_wr = true;
            if (f->sock->peer) {
                f->sock->peer->peer_shut_wr = true;
                sched_wake(f->sock->peer);
            }
        }
        return 0;
    }

    default:
        *handled = false;
        return -ENOSYS;
    }
}
