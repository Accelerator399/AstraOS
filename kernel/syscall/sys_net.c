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
#define AF_NETLINK 16
#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_RAW    3
#define SOCK_SEQPACKET 5
#define SOCK_NONBLOCK 04000
#define SOCK_CLOEXEC  02000000
#define SOCK_BUF_CAP  16384
#define MAX_SOCKETS   1024
#define ACCEPT_Q_CAP  32

#define SOL_SOCKET     1
#define IPPROTO_TCP    6
#define SO_REUSEADDR   2
#define SO_TYPE        3
#define SO_ERROR       4
#define SO_BROADCAST   6
#define SO_SNDBUF      7
#define SO_RCVBUF      8
#define SO_KEEPALIVE   9
#define SO_LINGER      13
#define SO_REUSEPORT   15
#define SO_PASSCRED    16
#define SO_PEERCRED    17
#define SO_RCVTIMEO    20
#define SO_SNDTIMEO    21
#define SO_ACCEPTCONN  30
#define SO_SNDBUFFORCE 32
#define SO_RCVBUFFORCE 33
#define SO_DOMAIN      39

#define MSG_DONTWAIT   0x40U
#define MSG_NOSIGNAL   0x4000U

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

struct linux_ucred {
    int32_t  pid;
    uint32_t uid;
    uint32_t gid;
};

struct ksocket {
    int      slot;
    int      domain;
    int      type;
    bool     nonblock;
    bool     bound;
    bool     reuseaddr;
    bool     listening;
    bool     connected;
    bool     closed;
    bool     peer_closed;
    bool     shut_rd;
    bool     shut_wr;
    int      sndbuf;
    int      rcvbuf;
    pid_t    cred_pid;
    uid_t    cred_uid;
    gid_t    cred_gid;
    uint16_t local_port;
    uint32_t local_ip;
    uint16_t peer_port;
    uint32_t peer_ip;
    char     unix_path[108];
    size_t   unix_path_len;

    /* Peer for connected stream sockets */
    struct ksocket *peer;
    /* Pending incoming connection queue for listening sockets */
    struct ksocket *accept_q[ACCEPT_Q_CAP];
    int             accept_cnt;

    /* Receive ring buffer */
    uint8_t *rx_buf;
    size_t   rx_head;
    size_t   rx_tail;
    size_t   rx_cnt;
};

static ksocket_t *g_socks[MAX_SOCKETS];
static uint16_t   g_ephemeral_port = 40000;

static ksocket_t *sock_alloc(int domain, int type, bool nonblock) {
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
    s->rx_buf = (uint8_t *)kmalloc(SOCK_BUF_CAP);
    if (!s->rx_buf) {
        kfree(s);
        return NULL;
    }
    s->slot = slot;
    s->domain = domain;
    s->type = type & 0xF;
    s->nonblock = nonblock;
    s->sndbuf = SOCK_BUF_CAP * 2;
    s->rcvbuf = SOCK_BUF_CAP * 2;
    proc_t *cur = proc_current();
    if (cur) {
        s->cred_pid = cur->tgid;
        s->cred_uid = cur->euid;
        s->cred_gid = cur->egid;
    }
    g_socks[slot] = s;
    return s;
}

void ksocket_set_nonblock(ksocket_t *s, bool nonblock) {
    if (s) s->nonblock = nonblock;
}

bool ksocket_can_read(ksocket_t *s) {
    if (!s) return true;
    if (s->listening) return s->accept_cnt > 0;
    return s->rx_cnt > 0 || s->peer_closed || (s->peer && s->peer->closed) || s->closed;
}

bool ksocket_can_write(ksocket_t *s) {
    if (!s || !s->peer || s->peer_closed) return true;
    return s->peer->rx_cnt < SOCK_BUF_CAP || s->peer->closed;
}

ssize_t ksocket_read(ksocket_t *s, void *buf, size_t len) {
    if (!s || !s->rx_buf) return -EBADF;
    if (len == 0) return 0;
    while (s->rx_cnt == 0) {
        if (s->closed || s->peer_closed || (s->peer && s->peer->closed)) return 0;
        if (s->nonblock) return -EAGAIN;
        if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
        sched_sleep(s, 0);
    }
    size_t n = MIN(len, s->rx_cnt);
    uint8_t *dst = (uint8_t *)buf;
    size_t first = MIN(n, SOCK_BUF_CAP - s->rx_head);
    memcpy(dst, s->rx_buf + s->rx_head, first);
    if (n > first) {
        memcpy(dst + first, s->rx_buf, n - first);
    }
    s->rx_head = (s->rx_head + n) % SOCK_BUF_CAP;
    s->rx_cnt -= n;
    if (s->peer) {
        if (s->rx_cnt == 0) sched_wake(s->peer);
        else sched_wake_n(s->peer, 1);
    }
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
            if (proc_has_deliverable_signal(g_current)) return -ERESTARTSYS;
            sched_sleep(s, 0);
            continue;
        }
        size_t chunk = MIN(len - written, SOCK_BUF_CAP - dst_sock->rx_cnt);
        size_t first = MIN(chunk, SOCK_BUF_CAP - dst_sock->rx_tail);
        memcpy(dst_sock->rx_buf + dst_sock->rx_tail, src + written, first);
        if (chunk > first) {
            memcpy(dst_sock->rx_buf, src + written + first, chunk - first);
        }
        dst_sock->rx_tail = (dst_sock->rx_tail + chunk) % SOCK_BUF_CAP;
        dst_sock->rx_cnt += chunk;
        written += chunk;
        sched_wake(dst_sock);
    }
    return (ssize_t)written;
}

void ksocket_close(ksocket_t *s) {
    if (!s) return;
    int slot = s->slot;
    if (slot >= 0 && slot < MAX_SOCKETS && g_socks[slot] == s) {
        g_socks[slot] = NULL;
    }
    s->closed = true;
    sched_wake(s);
    if (s->peer) {
        ksocket_t *peer = s->peer;
        s->peer = NULL;
        peer->peer = NULL;
        peer->peer_closed = true;
        sched_wake(peer);
    }
    for (int i = 0; i < s->accept_cnt; i++) {
        if (s->accept_q[i]) {
            ksocket_close(s->accept_q[i]);
            s->accept_q[i] = NULL;
        }
    }
    s->accept_cnt = 0;
    if (s->rx_buf) { kfree(s->rx_buf); s->rx_buf = NULL; }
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

int64_t sys_net_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5, bool *handled) {
    proc_t *p = proc_current();
    *handled = true;

    switch (nr) {
    case SYS_socket: {
        int domain = (int)(int32_t)a0, type = (int)(int32_t)a1;
        if (domain != AF_UNIX && domain != AF_INET && domain != AF_INET6 && domain != AF_NETLINK) {
            return -EAFNOSUPPORT;
        }
        int stype = type & 0xF;
        if (type & ~(0xF | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
        if (stype != SOCK_STREAM && stype != SOCK_DGRAM && stype != SOCK_RAW && stype != SOCK_SEQPACKET) {
            return -EINVAL;
        }
        if (stype == SOCK_RAW && p->euid != 0) return -EPERM;
        ksocket_t *s = sock_alloc(domain, type, (type & SOCK_NONBLOCK) != 0);
        if (!s) return -ENOMEM;
        int fd = install_sock_fd(p, s, (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
        if (fd < 0) ksocket_close(s);
        return fd;
    }

    case SYS_socketpair: {
        int domain = (int)(int32_t)a0, type = (int)(int32_t)a1;
        if (domain != AF_UNIX && domain != AF_INET && domain != AF_INET6) return -EAFNOSUPPORT;
        if (domain != AF_UNIX) return -EOPNOTSUPP;
        int stype = type & 0xF;
        if (type & ~(0xF | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
        if (stype != SOCK_STREAM && stype != SOCK_DGRAM && stype != SOCK_SEQPACKET) return -ESOCKTNOSUPPORT;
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
        if (f->sock->bound) return -EINVAL;
        int salen = (int)(int32_t)a2;
        if (salen < 2 || salen > 128) return -EINVAL;
        uint8_t sa[128];
        memset(sa, 0, sizeof(sa));
        if (copy_from_user(sa, a1, (size_t)salen) < 0) return -EFAULT;
        uint16_t fam = *(uint16_t *)sa;
        if (f->sock->domain == AF_INET) {
            if (salen < 16) return -EINVAL;
            if (fam != AF_INET && fam != 0) return -EAFNOSUPPORT;
            uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
            if (port > 0 && port < 1024 && p->euid != 0) return -EACCES;
            if (port > 0) {
                for (int i = 0; i < MAX_SOCKETS; i++) {
                    ksocket_t *c = g_socks[i];
                    if (c && c != f->sock && c->bound && c->domain == AF_INET &&
                        c->local_port == port && !(c->reuseaddr && f->sock->reuseaddr)) {
                        return -EADDRINUSE;
                    }
                }
            } else {
                for (int tries = 0; tries < 2000; tries++) {
                    uint16_t cand = g_ephemeral_port++;
                    if (g_ephemeral_port < 40000) g_ephemeral_port = 40000;
                    bool used = false;
                    for (int i = 0; i < MAX_SOCKETS; i++) {
                        if (g_socks[i] && g_socks[i]->bound && g_socks[i]->local_port == cand) {
                            used = true;
                            break;
                        }
                    }
                    if (!used) { port = cand; break; }
                }
            }
            f->sock->local_port = port;
            memcpy(&f->sock->local_ip, sa + 4, 4);
            f->sock->bound = true;
        } else if (f->sock->domain == AF_UNIX) {
            if (fam != AF_UNIX) return -EINVAL;
            if (salen == 2) {
                /* Autobind abstract socket */
                f->sock->unix_path[0] = '\0';
                f->sock->unix_path[1] = 'a';
                f->sock->unix_path[2] = (char)('0' + (f->sock->slot % 10));
                f->sock->unix_path[3] = (char)('0' + ((f->sock->slot / 10) % 10));
                f->sock->unix_path[4] = '\0';
                f->sock->unix_path_len = 4;
                f->sock->bound = true;
            } else if (sa[2] == '\0') {
                /* Abstract namespace */
                size_t plen = MIN((size_t)(salen - 2), sizeof(f->sock->unix_path));
                for (int i = 0; i < MAX_SOCKETS; i++) {
                    ksocket_t *c = g_socks[i];
                    if (c && c != f->sock && c->bound && c->domain == AF_UNIX &&
                        c->unix_path_len == plen && memcmp(c->unix_path, sa + 2, plen) == 0) {
                        return -EADDRINUSE;
                    }
                }
                memcpy(f->sock->unix_path, sa + 2, plen);
                f->sock->unix_path_len = plen;
                f->sock->bound = true;
            } else {
                char upath[108];
                size_t plen = MIN((size_t)(salen - 2), sizeof(upath) - 1);
                memcpy(upath, sa + 2, plen);
                upath[plen] = '\0';
                vnode_t *exist = NULL;
                if (vfs_lookup_path(p->cwd, upath, false, &exist, NULL) == 0) {
                    vnode_unref(exist);
                    return -EADDRINUSE;
                }
                vnode_t *parent = NULL;
                char leaf[MAX_NAME + 1];
                char pdir[MAX_PATH];
                int rc = vfs_lookup_parent(p->cwd, upath, &parent, leaf, pdir);
                if (rc < 0) return rc;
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
                    strncpy(f->sock->unix_path, norm, sizeof(f->sock->unix_path) - 1);
                } else {
                    strncpy(f->sock->unix_path, upath, sizeof(f->sock->unix_path) - 1);
                }
                f->sock->unix_path[sizeof(f->sock->unix_path) - 1] = '\0';
                f->sock->unix_path_len = strlen(f->sock->unix_path);
                f->sock->bound = true;
            }
        } else {
            f->sock->bound = true;
        }
        return 0;
    }

    case SYS_listen: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        if (f->sock->type == SOCK_DGRAM) return -EOPNOTSUPP;
        f->sock->listening = true;
        return 0;
    }

    case SYS_connect: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        int salen = (int)(int32_t)a2;
        if (salen < 2 || salen > 128) return -EINVAL;
        uint8_t sa[128];
        memset(sa, 0, sizeof(sa));
        if (copy_from_user(sa, a1, (size_t)salen) < 0) return -EFAULT;
        uint16_t fam = *(uint16_t *)sa;
        ksocket_t *srv = NULL;
        if (fam == AF_INET && salen >= 16) {
            uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
            f->sock->peer_port = port;
            for (int i = 0; i < MAX_SOCKETS; i++) {
                ksocket_t *cand = g_socks[i];
                if (cand && cand->local_port == port &&
                    (cand->listening || cand->type == SOCK_DGRAM)) {
                    srv = cand;
                    break;
                }
            }
        } else if (fam == AF_UNIX && salen > 2) {
            if (sa[2] == '\0') {
                size_t plen = MIN((size_t)(salen - 2), sizeof(f->sock->unix_path));
                for (int i = 0; i < MAX_SOCKETS; i++) {
                    ksocket_t *cand = g_socks[i];
                    if (cand && (cand->listening || cand->type == SOCK_DGRAM) &&
                        cand->unix_path_len == plen && memcmp(cand->unix_path, sa + 2, plen) == 0) {
                        srv = cand;
                        break;
                    }
                }
            } else {
                char upath[108], norm[MAX_PATH];
                size_t plen = MIN((size_t)(salen - 2), sizeof(upath) - 1);
                memcpy(upath, sa + 2, plen);
                upath[plen] = '\0';
                if (vfs_normalize_path(p->cwd, upath, norm, sizeof(norm)) < 0) {
                    strncpy(norm, upath, sizeof(norm) - 1);
                    norm[sizeof(norm) - 1] = '\0';
                }
                for (int i = 0; i < MAX_SOCKETS; i++) {
                    ksocket_t *cand = g_socks[i];
                    if (cand && (cand->listening || cand->type == SOCK_DGRAM) &&
                        (strcmp(cand->unix_path, norm) == 0 || strcmp(cand->unix_path, upath) == 0)) {
                        srv = cand;
                        break;
                    }
                }
            }
        }
        if (!srv) return -ECONNREFUSED;
        if (f->sock->type == SOCK_DGRAM) {
            f->sock->peer = srv;
            f->sock->connected = true;
            return 0;
        }
        if (srv->accept_cnt >= ACCEPT_Q_CAP) return -ECONNREFUSED;
        ksocket_t *srv_side = sock_alloc(srv->domain, srv->type, false);
        if (!srv_side) return -ENOMEM;
        srv_side->cred_pid = srv->cred_pid;
        srv_side->cred_uid = srv->cred_uid;
        srv_side->cred_gid = srv->cred_gid;
        srv_side->local_port = srv->local_port;
        srv_side->peer_port = f->sock->local_port ? f->sock->local_port : g_ephemeral_port++;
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
        if (nr == SYS_accept4 && (a3 & ~(uint64_t)(SOCK_NONBLOCK | SOCK_CLOEXEC))) {
            return -EINVAL;
        }
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        if (f->sock->type == SOCK_DGRAM) return -EOPNOTSUPP;
        if (!f->sock->listening) return -EINVAL;
        uint32_t ulen = 0;
        if (a1) {
            if (!a2) return -EFAULT;
            if (copy_from_user(&ulen, a2, sizeof(ulen)) < 0) return -EFAULT;
            if ((int32_t)ulen < 0) return -EINVAL;
        }
        ksocket_t *srv = f->sock;
        while (srv->accept_cnt == 0) {
            if (srv->nonblock) return -EAGAIN;
            if (proc_has_deliverable_signal(p)) return -ERESTARTSYS;
            sched_sleep(srv, 10000000ULL);
        }
        ksocket_t *conn = srv->accept_q[0];
        for (int i = 1; i < srv->accept_cnt; i++) srv->accept_q[i - 1] = srv->accept_q[i];
        srv->accept_cnt--;
        if (nr == SYS_accept4 && (a3 & SOCK_NONBLOCK)) {
            ksocket_set_nonblock(conn, true);
        }
        if (a1) {
            uint8_t sa[16];
            memset(sa, 0, sizeof(sa));
            *(uint16_t *)sa = (uint16_t)conn->domain;
            sa[2] = (uint8_t)(conn->peer_port >> 8);
            sa[3] = (uint8_t)(conn->peer_port & 0xFF);
            sa[4] = 127; sa[5] = 0; sa[6] = 0; sa[7] = 1;
            uint32_t slen = 16;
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
        uint32_t flags = (uint32_t)a3;
        size_t len = (size_t)a2;
        if ((ssize_t)len < 0) return -EINVAL;
        uint8_t *kbuf = (uint8_t *)kmalloc(len ? len : 1);
        if (!kbuf) return -ENOMEM;
        if (len && copy_from_user(kbuf, a1, len) < 0) { kfree(kbuf); return -EFAULT; }
        /* If unconnected DGRAM with dest addr, locate peer */
        if (!f->sock->peer && a4) {
            uint8_t sa[32];
            if (copy_from_user(sa, a4, MIN((size_t)a5, sizeof(sa))) == 0) {
                uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
                for (int i = 0; i < MAX_SOCKETS; i++) {
                    if (g_socks[i] && g_socks[i]->local_port == port) {
                        f->sock->peer = g_socks[i];
                        break;
                    }
                }
            }
        }
        bool saved_nb = f->sock->nonblock;
        if (flags & MSG_DONTWAIT) f->sock->nonblock = true;
        ssize_t r = ksocket_write(f->sock, kbuf, len);
        f->sock->nonblock = saved_nb;
        if (r == -EPIPE && !(flags & MSG_NOSIGNAL)) {
            proc_send_signal(p, SIGPIPE);
        }
        kfree(kbuf);
        return r;
    }

    case SYS_recvfrom: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        uint32_t flags = (uint32_t)a3;
        size_t len = (size_t)a2;
        if ((ssize_t)len < 0) return -EINVAL;
        uint8_t *kbuf = (uint8_t *)kmalloc(len ? len : 1);
        if (!kbuf) return -ENOMEM;
        bool saved_nb = f->sock->nonblock;
        if (flags & MSG_DONTWAIT) f->sock->nonblock = true;
        ssize_t r = ksocket_read(f->sock, kbuf, len);
        f->sock->nonblock = saved_nb;
        if (r > 0 && copy_to_user(a1, kbuf, (size_t)r) < 0) r = -EFAULT;
        kfree(kbuf);
        return r;
    }

    case SYS_sendmsg:
    case SYS_recvmsg: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        uint32_t flags = (uint32_t)a2;
        struct linux_msghdr mh;
        if (copy_from_user(&mh, a1, sizeof(mh)) < 0) return -EFAULT;
        if (mh.msg_iovlen > 1024) return -EMSGSIZE;
        if (mh.msg_iovlen == 0) return 0;
        struct sock_iovec *iovs = (struct sock_iovec *)kmalloc(mh.msg_iovlen * sizeof(struct sock_iovec));
        if (!iovs) return -ENOMEM;
        if (copy_from_user(iovs, mh.msg_iov, mh.msg_iovlen * sizeof(struct sock_iovec)) < 0) {
            kfree(iovs);
            return -EFAULT;
        }
        bool is_send = (nr == SYS_sendmsg);
        bool saved_nb = f->sock->nonblock;
        if (flags & MSG_DONTWAIT) f->sock->nonblock = true;
        ssize_t total = 0;
        uint8_t *kbuf = (uint8_t *)kmalloc(SOCK_BUF_CAP);
        if (!kbuf) { f->sock->nonblock = saved_nb; kfree(iovs); return -ENOMEM; }
        for (size_t i = 0; i < mh.msg_iovlen; i++) {
            size_t rem = iovs[i].iov_len;
            vaddr_t uptr = iovs[i].iov_base;
            while (rem > 0) {
                size_t ch = MIN(rem, (size_t)SOCK_BUF_CAP);
                ssize_t r;
                if (is_send) {
                    if (copy_from_user(kbuf, uptr, ch) < 0) {
                        if (total == 0) total = -EFAULT;
                        goto msg_done;
                    }
                    r = ksocket_write(f->sock, kbuf, ch);
                } else {
                    r = ksocket_read(f->sock, kbuf, ch);
                    if (r > 0 && copy_to_user(uptr, kbuf, (size_t)r) < 0) {
                        if (total == 0) total = -EFAULT;
                        goto msg_done;
                    }
                }
                if (r < 0) {
                    if (total == 0) total = r;
                    goto msg_done;
                }
                if (r == 0) goto msg_done;
                total += r;
                uptr += (vaddr_t)r;
                rem  -= (size_t)r;
                if ((size_t)r < ch || !is_send) goto msg_done;
            }
        }
    msg_done:
        f->sock->nonblock = saved_nb;
        if (is_send && total == -EPIPE && !(flags & MSG_NOSIGNAL)) {
            proc_send_signal(p, SIGPIPE);
        }
        if (!is_send && total >= 0) {
            mh.msg_controllen = 0;
            mh.msg_flags = 0;
            copy_to_user(a1, &mh, sizeof(mh));
        }
        kfree(kbuf);
        kfree(iovs);
        return total;
    }

    case SYS_getsockname:
    case SYS_getpeername: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        if (nr == SYS_getpeername && !f->sock->connected) return -ENOTCONN;
        if (!a1 || !a2) return -EFAULT;
        int32_t ulen = 0;
        if (copy_from_user(&ulen, a2, sizeof(ulen)) < 0) return -EFAULT;
        if (ulen < 0) return -EINVAL;
        uint8_t sa[112];
        memset(sa, 0, sizeof(sa));
        *(uint16_t *)sa = (uint16_t)f->sock->domain;
        uint32_t slen = 2;
        if (f->sock->domain == AF_INET) {
            uint16_t port = (nr == SYS_getsockname) ? f->sock->local_port : f->sock->peer_port;
            sa[2] = (uint8_t)(port >> 8);
            sa[3] = (uint8_t)(port & 0xFF);
            if (nr == SYS_getsockname && f->sock->local_ip) {
                memcpy(sa + 4, &f->sock->local_ip, 4);
            } else {
                sa[4] = 127; sa[5] = 0; sa[6] = 0; sa[7] = 1;
            }
            slen = 16;
        } else if (f->sock->domain == AF_UNIX) {
            ksocket_t *src = (nr == SYS_getsockname) ? f->sock : f->sock->peer;
            if (src && src->bound && src->unix_path_len > 0) {
                size_t pl = MIN(src->unix_path_len, sizeof(sa) - 3);
                memcpy(sa + 2, src->unix_path, pl);
                slen = (uint32_t)(2 + pl + (src->unix_path[0] == '\0' ? 0 : 1));
            }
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
        int level = (int)(int32_t)a1, optname = (int)(int32_t)a2;
        int32_t optlen = (int32_t)a4;
        if (optlen < 0) return -EINVAL;
        if (level == SOL_SOCKET) {
            switch (optname) {
            case SO_REUSEADDR: {
                if (optlen < 4) return -EINVAL;
                int32_t v = 0;
                if (copy_from_user(&v, a3, sizeof(v)) < 0) return -EFAULT;
                f->sock->reuseaddr = (v != 0);
                return 0;
            }
            case SO_SNDBUF:
            case SO_SNDBUFFORCE: {
                if (optlen < 4) return -EINVAL;
                int32_t v = 0;
                if (copy_from_user(&v, a3, sizeof(v)) < 0) return -EFAULT;
                if (v < 2048) v = 2048;
                if (v > (1 << 20)) v = (1 << 20);
                f->sock->sndbuf = v * 2;
                return 0;
            }
            case SO_RCVBUF:
            case SO_RCVBUFFORCE: {
                if (optlen < 4) return -EINVAL;
                int32_t v = 0;
                if (copy_from_user(&v, a3, sizeof(v)) < 0) return -EFAULT;
                if (v < 2048) v = 2048;
                if (v > (1 << 20)) v = (1 << 20);
                f->sock->rcvbuf = v * 2;
                return 0;
            }
            case SO_BROADCAST:
            case SO_KEEPALIVE:
            case SO_LINGER:
            case SO_REUSEPORT:
            case SO_PASSCRED:
            case SO_RCVTIMEO:
            case SO_SNDTIMEO: {
                uint8_t tmp[32];
                if (optlen > 0 && copy_from_user(tmp, a3, MIN((size_t)optlen, sizeof(tmp))) < 0) {
                    return -EFAULT;
                }
                return 0;
            }
            default:
                return -ENOPROTOOPT;
            }
        }
        if (level == IPPROTO_TCP) {
            uint8_t tmp[16];
            if (optlen > 0 && copy_from_user(tmp, a3, MIN((size_t)optlen, sizeof(tmp))) < 0) return -EFAULT;
            return 0;
        }
        return -ENOPROTOOPT;
    }

    case SYS_getsockopt: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        int level = (int)(int32_t)a1, optname = (int)(int32_t)a2;
        if (!a3 || !a4) return -EFAULT;
        int32_t optlen = 0;
        if (copy_from_user(&optlen, a4, sizeof(optlen)) < 0) return -EFAULT;
        if (optlen < 0) return -EINVAL;
        if (level == SOL_SOCKET) {
            if (optname == SO_PEERCRED) {
                struct linux_ucred cr;
                if (f->sock->peer) {
                    cr.pid = f->sock->peer->cred_pid;
                    cr.uid = f->sock->peer->cred_uid;
                    cr.gid = f->sock->peer->cred_gid;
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
            int32_t val = 0;
            switch (optname) {
            case SO_REUSEADDR:  val = f->sock->reuseaddr ? 1 : 0; break;
            case SO_TYPE:       val = f->sock->type; break;
            case SO_ERROR:      val = 0; break;
            case SO_SNDBUF:     val = f->sock->sndbuf; break;
            case SO_RCVBUF:     val = f->sock->rcvbuf; break;
            case SO_ACCEPTCONN: val = f->sock->listening ? 1 : 0; break;
            case SO_DOMAIN:     val = f->sock->domain; break;
            default:            return -ENOPROTOOPT;
            }
            uint32_t sz = (uint32_t)MIN((size_t)optlen, sizeof(val));
            if (sz > 0 && copy_to_user(a3, &val, sz) < 0) return -EFAULT;
            if (copy_to_user(a4, &sz, sizeof(sz)) < 0) return -EFAULT;
            return 0;
        }
        return -ENOPROTOOPT;
    }

    case SYS_shutdown: {
        file_t *f = NULL;
        int frc = get_socket_file(p, (int)(int32_t)a0, &f);
        if (frc < 0) return frc;
        int how = (int)(int32_t)a1;
        if (how < 0 || how > 2) return -EINVAL;
        if (!f->sock->connected) return -ENOTCONN;
        if (how == 0 || how == 2) f->sock->shut_rd = true;
        if (how == 1 || how == 2) {
            f->sock->shut_wr = true;
            if (f->sock->peer) {
                f->sock->peer->peer_closed = true;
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
