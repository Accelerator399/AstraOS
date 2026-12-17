#include "syscall.h"
#include "fs.h"
#include "mm.h"
#include "proc.h"
#include "string.h"
#include "errno.h"

/*
 * Lightweight In-Kernel Loopback Socket Layer (AF_UNIX & AF_INET Stream/Dgram)
 * Supports socketpair, bind, listen, accept, connect, sendto, recvfrom, shutdown.
 */

#define AF_UNIX  1
#define AF_INET  2
#define AF_INET6 10
#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_NONBLOCK 04000
#define SOCK_CLOEXEC  02000000
#define SOCK_BUF_CAP  32768
#define MAX_SOCKETS   64

struct ksocket {
    bool     used;
    int      domain;
    int      type;
    bool     nonblock;
    bool     listening;
    bool     connected;
    bool     closed;
    uint16_t local_port;
    uint32_t local_ip;
    uint16_t peer_port;
    uint32_t peer_ip;
    char     unix_path[108];

    /* Peer for connected stream sockets */
    struct ksocket *peer;
    /* Pending incoming connection queue for listening sockets */
    struct ksocket *accept_q[8];
    int             accept_cnt;

    /* Receive ring buffer */
    uint8_t *rx_buf;
    size_t   rx_head;
    size_t   rx_tail;
    size_t   rx_cnt;
};

static ksocket_t g_socks[MAX_SOCKETS];
static uint16_t  g_ephemeral_port = 40000;

static ksocket_t *sock_alloc(int domain, int type, bool nonblock) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!g_socks[i].used) {
            memset(&g_socks[i], 0, sizeof(g_socks[i]));
            g_socks[i].used = true;
            g_socks[i].domain = domain;
            g_socks[i].type = type & 0xF;
            g_socks[i].nonblock = nonblock;
            g_socks[i].rx_buf = (uint8_t *)kmalloc(SOCK_BUF_CAP);
            if (!g_socks[i].rx_buf) { g_socks[i].used = false; return NULL; }
            return &g_socks[i];
        }
    }
    return NULL;
}

bool ksocket_can_read(ksocket_t *s) {
    if (!s) return true;
    if (s->listening) return s->accept_cnt > 0;
    return s->rx_cnt > 0 || (s->peer && s->peer->closed) || s->closed;
}

bool ksocket_can_write(ksocket_t *s) {
    if (!s || !s->peer) return true;
    return s->peer->rx_cnt < SOCK_BUF_CAP || s->peer->closed;
}

ssize_t ksocket_read(ksocket_t *s, void *buf, size_t len) {
    if (!s || !s->rx_buf) return -EBADF;
    if (len == 0) return 0;
    while (s->rx_cnt == 0) {
        if (s->closed || (s->peer && s->peer->closed)) return 0;
        if (s->nonblock) return -EAGAIN;
        if (g_current && (g_current->sig_pending & ~g_current->sig_mask)) return -EINTR;
        sched_sleep(s, 10000000ULL);
    }
    size_t n = MIN(len, s->rx_cnt);
    uint8_t *dst = (uint8_t *)buf;
    for (size_t i = 0; i < n; i++) {
        dst[i] = s->rx_buf[s->rx_head];
        s->rx_head = (s->rx_head + 1) % SOCK_BUF_CAP;
    }
    s->rx_cnt -= n;
    if (s->peer) sched_wake(s->peer);
    return (ssize_t)n;
}

ssize_t ksocket_write(ksocket_t *s, const void *buf, size_t len) {
    if (!s) return -EBADF;
    ksocket_t *dst_sock = s->peer;
    if (!dst_sock || !dst_sock->rx_buf || dst_sock->closed) return -EPIPE;
    const uint8_t *src = (const uint8_t *)buf;
    size_t written = 0;
    while (written < len) {
        if (dst_sock->closed) return written > 0 ? (ssize_t)written : -EPIPE;
        if (dst_sock->rx_cnt == SOCK_BUF_CAP) {
            if (s->nonblock) return written > 0 ? (ssize_t)written : -EAGAIN;
            if (written > 0) return (ssize_t)written;
            sched_sleep(s, 10000000ULL);
            continue;
        }
        size_t chunk = MIN(len - written, SOCK_BUF_CAP - dst_sock->rx_cnt);
        for (size_t i = 0; i < chunk; i++) {
            dst_sock->rx_buf[dst_sock->rx_tail] = src[written + i];
            dst_sock->rx_tail = (dst_sock->rx_tail + 1) % SOCK_BUF_CAP;
        }
        dst_sock->rx_cnt += chunk;
        written += chunk;
        sched_wake(dst_sock);
    }
    return (ssize_t)written;
}

void ksocket_close(ksocket_t *s) {
    if (!s || !s->used) return;
    s->closed = true;
    if (s->peer) {
        sched_wake(s->peer);
        s->peer->peer = NULL;
        s->peer = NULL;
    }
    if (s->rx_buf) { kfree(s->rx_buf); s->rx_buf = NULL; }
    s->used = false;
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

int64_t sys_net_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5, bool *handled) {
    proc_t *p = proc_current();
    *handled = true;

    switch (nr) {
    case SYS_socket: {
        int domain = (int)a0, type = (int)a1;
        ksocket_t *s = sock_alloc(domain, type, (type & SOCK_NONBLOCK) != 0);
        if (!s) return -ENOMEM;
        int fd = install_sock_fd(p, s, (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
        if (fd < 0) ksocket_close(s);
        return fd;
    }

    case SYS_socketpair: {
        int domain = (int)a0, type = (int)a1;
        ksocket_t *s0 = sock_alloc(domain, type, (type & SOCK_NONBLOCK) != 0);
        ksocket_t *s1 = sock_alloc(domain, type, (type & SOCK_NONBLOCK) != 0);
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
        if (copy_to_user(a3, fds, sizeof(fds)) < 0) return -EFAULT;
        return 0;
    }

    case SYS_bind: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_SOCKET || !f->sock) return -ENOTSOCK;
        uint8_t sa[128];
        size_t alen = MIN((size_t)a2, sizeof(sa));
        if (copy_from_user(sa, a1, alen) < 0) return -EFAULT;
        uint16_t fam = *(uint16_t *)sa;
        if (fam == AF_INET && alen >= 8) {
            uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
            if (port == 0) port = g_ephemeral_port++;
            f->sock->local_port = port;
            memcpy(&f->sock->local_ip, sa + 4, 4);
        } else if (fam == AF_UNIX && alen > 2) {
            size_t plen = MIN(alen - 2, sizeof(f->sock->unix_path) - 1);
            memcpy(f->sock->unix_path, sa + 2, plen);
            f->sock->unix_path[plen] = '\0';
        }
        return 0;
    }

    case SYS_listen: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_SOCKET || !f->sock) return -ENOTSOCK;
        f->sock->listening = true;
        return 0;
    }

    case SYS_connect: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_SOCKET || !f->sock) return -ENOTSOCK;
        uint8_t sa[128];
        size_t alen = MIN((size_t)a2, sizeof(sa));
        if (copy_from_user(sa, a1, alen) < 0) return -EFAULT;
        uint16_t fam = *(uint16_t *)sa;
        ksocket_t *srv = NULL;
        if (fam == AF_INET && alen >= 8) {
            uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
            f->sock->peer_port = port;
            for (int i = 0; i < MAX_SOCKETS; i++) {
                if (g_socks[i].used && g_socks[i].local_port == port &&
                    (g_socks[i].listening || g_socks[i].type == SOCK_DGRAM)) {
                    srv = &g_socks[i];
                    break;
                }
            }
        } else if (fam == AF_UNIX && alen > 2) {
            char upath[108];
            size_t plen = MIN(alen - 2, sizeof(upath) - 1);
            memcpy(upath, sa + 2, plen);
            upath[plen] = '\0';
            for (int i = 0; i < MAX_SOCKETS; i++) {
                if (g_socks[i].used && g_socks[i].listening && strcmp(g_socks[i].unix_path, upath) == 0) {
                    srv = &g_socks[i];
                    break;
                }
            }
        }
        if (!srv) return -ECONNREFUSED;
        if (f->sock->type == SOCK_DGRAM) {
            f->sock->peer = srv;
            f->sock->connected = true;
            return 0;
        }
        if (srv->accept_cnt >= 8) return -ECONNREFUSED;
        ksocket_t *srv_side = sock_alloc(srv->domain, srv->type, false);
        if (!srv_side) return -ENOMEM;
        srv_side->local_port = srv->local_port;
        srv_side->peer = f->sock;
        srv_side->connected = true;
        f->sock->peer = srv_side;
        f->sock->connected = true;
        srv->accept_q[srv->accept_cnt++] = srv_side;
        sched_wake(srv);
        return 0;
    }

    case SYS_accept:
    case SYS_accept4: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_SOCKET || !f->sock || !f->sock->listening) return -EINVAL;
        ksocket_t *srv = f->sock;
        while (srv->accept_cnt == 0) {
            if (srv->nonblock) return -EAGAIN;
            if (p->sig_pending & ~p->sig_mask) return -EINTR;
            sched_sleep(srv, 10000000ULL);
        }
        ksocket_t *conn = srv->accept_q[0];
        for (int i = 1; i < srv->accept_cnt; i++) srv->accept_q[i - 1] = srv->accept_q[i];
        srv->accept_cnt--;
        uint32_t fl = (nr == SYS_accept4 && (a3 & SOCK_CLOEXEC)) ? FD_CLOEXEC : 0;
        int nfd = install_sock_fd(p, conn, fl);
        if (nfd < 0) ksocket_close(conn);
        return nfd;
    }

    case SYS_sendto: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_SOCKET || !f->sock) return -ENOTSOCK;
        size_t len = (size_t)a2;
        uint8_t *kbuf = (uint8_t *)kmalloc(len ? len : 1);
        if (!kbuf) return -ENOMEM;
        if (len && copy_from_user(kbuf, a1, len) < 0) { kfree(kbuf); return -EFAULT; }
        /* If unconnected DGRAM with dest addr, locate peer */
        if (!f->sock->peer && a4) {
            uint8_t sa[32];
            if (copy_from_user(sa, a4, MIN((size_t)a5, sizeof(sa))) == 0) {
                uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
                for (int i = 0; i < MAX_SOCKETS; i++) {
                    if (g_socks[i].used && g_socks[i].local_port == port) {
                        f->sock->peer = &g_socks[i];
                        break;
                    }
                }
            }
        }
        ssize_t r = ksocket_write(f->sock, kbuf, len);
        kfree(kbuf);
        return r;
    }

    case SYS_recvfrom: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_SOCKET || !f->sock) return -ENOTSOCK;
        size_t len = (size_t)a2;
        uint8_t *kbuf = (uint8_t *)kmalloc(len ? len : 1);
        if (!kbuf) return -ENOMEM;
        ssize_t r = ksocket_read(f->sock, kbuf, len);
        if (r > 0 && copy_to_user(a1, kbuf, (size_t)r) < 0) r = -EFAULT;
        kfree(kbuf);
        return r;
    }

    case SYS_getsockname:
    case SYS_getpeername: {
        file_t *f = fd_get(p->fdt, (int)a0);
        if (!f || f->type != FILE_TYPE_SOCKET || !f->sock) return -ENOTSOCK;
        uint8_t sa[16];
        memset(sa, 0, sizeof(sa));
        *(uint16_t *)sa = (uint16_t)f->sock->domain;
        uint16_t port = (nr == SYS_getsockname) ? f->sock->local_port : f->sock->peer_port;
        sa[2] = (uint8_t)(port >> 8);
        sa[3] = (uint8_t)(port & 0xFF);
        sa[4] = 127; sa[5] = 0; sa[6] = 0; sa[7] = 1;
        uint32_t slen = 16;
        if (a1) copy_to_user(a1, sa, slen);
        if (a2) copy_to_user(a2, &slen, sizeof(slen));
        return 0;
    }

    case SYS_setsockopt:
    case SYS_getsockopt:
    case SYS_shutdown:
        return 0;

    default:
        *handled = false;
        return -ENOSYS;
    }
}
