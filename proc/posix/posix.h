#pragma once

// A real POSIX compatibility shim (Faza I point 13) - open()/read()/
// write()/close()/lseek() from the roadmap's own point 13 text, plus a
// real errno, O_RDWR, SEEK_CUR/SEEK_END, unlink(), stat(), and fcntl()
// (Faza I point 13, item 11 of the round-2 completion order). Still a
// thin second skin over the already-tested File-object syscalls (44-48,
// see gui_toolkit.h's gt_file_* wrappers) and the new VFS stat/unlink
// syscalls (97/98) underneath - not a duplicate implementation, not a
// real libc. What's still deliberately NOT here: no O_CREAT/O_TRUNC/
// O_APPEND flags (open()'s own permissive "just works" semantics already
// cover create-if-missing and truncate-on-write-open), no F_SETFL mutable
// flags (this kernel has no non-blocking I/O or O_APPEND to toggle), no
// dup()/fork() interaction for file descriptors (this shim's own fd
// table is per-open()-call only, never inherited or duplicated).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../gui_toolkit.h"
#include "../gui_toolkit/socket.h"

#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

// Real POSIX/Linux numeric values, not made up - so a program written
// against this shim that happens to hardcode these numbers (instead of
// the symbolic names) still works.
#define EIO 5
#define EBADF 9
#define ENOENT 2
#define EACCES 13
#define EINVAL 22
#define EAGAIN 11
#define EDESTADDRREQ 89
#define EMSGSIZE 90
#define EOPNOTSUPP 95
#define EAFNOSUPPORT 97
#define EADDRINUSE 98
#define ECONNREFUSED 111

// static (not a real per-thread errno_location()) - keeps this a safe
// tentative definition even if some future program includes this header
// from more than one of its own translation units (GCC's -fno-common
// default would otherwise turn a second plain global definition into a
// real link error). Real thread-local errno would need a per-thread
// storage mechanism this kernel doesn't have yet - a known, documented
// simplification, not a silent gap.
static int errno;

// fcntl(F_GETFL) needs to answer with the access mode a fd was opened
// with. Rather than add a new syscall just to ask the kernel something
// this shim's own open() already knows, track it here - safe precisely
// because this shim's fd never outlives or gets duplicated past what
// open()/close() here already manage (no dup()/fork()-across-fd
// semantics exist in this shim to break that invariant).
#define POSIX_MAX_FDS 8  // mirrors proc/ipc/object/object.h's HANDLES_PER_PROCESS
static int g_posix_fd_access[POSIX_MAX_FDS];

static __attribute__((unused)) int open(const char* path, int flags) {
    int fd = gt_file_open(path, flags);
    if (fd < 0) {
        errno = fd == -2 ? EACCES : ENOENT;
        return -1;
    }
    if (fd < POSIX_MAX_FDS) {
        g_posix_fd_access[fd] = flags;
    }
    return fd;
}

static __attribute__((unused)) int read(int fd, void* buf, uint32_t count) {
    int n = gt_file_read(fd, (uint8_t*) buf, count);
    if (n < 0) {
        errno = EBADF;
        return -1;
    }
    return n;
}

static __attribute__((unused)) int write(int fd, const void* buf, uint32_t count) {
    int n = gt_file_write(fd, (const uint8_t*) buf, count);
    if (n < 0) {
        errno = EBADF;
        return -1;
    }
    return n;
}

// Real POSIX lseek() - SEEK_SET/CUR/END, signed offset, returns the
// resulting absolute offset (not just 0/-1) straight from
// file_object_seek()'s own real cursor arithmetic (kernel/ipc/file/
// file.c), which now does the SEEK_CUR/END math itself so this stays a
// single round trip, not a racy separate query-then-seek.
static __attribute__((unused)) int lseek(int fd, int64_t offset, int whence) {
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
        errno = EINVAL;
        return -1;
    }
    int64_t result = gt_file_seek(fd, offset, whence);
    if (result < 0) {
        errno = EINVAL;
        return -1;
    }
    return (int) result;
}

// One fd space for files and sockets (both are kernel handles), so
// close() tries each kind - each syscall checks the handle's real object
// type and refuses anything else without side effects.
static __attribute__((unused)) int close(int fd) {
    if (gt_file_close(fd) || gt_socket_close(fd)) {
        return 0;
    }
    errno = EBADF;
    return -1;
}

// Real unlink() (Faza I point 13, item 11) - wraps the new VFS-aware
// delete (syscall 98, gt_vfs_unlink), a real permission-gated removal
// (MODE_OWNER_ONLY_WRITE, same as write()'s own underlying check) unlike
// gt_fs_delete's raw, VFS-unaware, unprotected removal.
static __attribute__((unused)) int unlink(const char* path) {
    if (!gt_vfs_unlink((char*) path)) {
        errno = ENOENT;
        return -1;
    }
    return 0;
}

// Explicitly NOT the real POSIX st_mode bit layout (S_IFREG/S_IFDIR/
// permission bits) - this kernel's own file "mode" already means
// something different (MODE_OWNER_ONLY_READ/WRITE, a restriction mask,
// not a Unix permission field). st_mode here carries those same bits
// verbatim; st_is_dir is a separate, honest field instead of overloading
// st_mode with fabricated S_IFDIR-style values that would mean nothing
// real on this filesystem.
typedef struct {
    uint32_t st_size;
    bool st_is_dir;
    uint8_t st_owner_uid;
    uint8_t st_mode;
} stat_t;

// Real stat() (Faza I point 13, item 11) - wraps the new VFS-aware stat
// (syscall 97, gt_vfs_stat). No permission check needed, matching real
// POSIX stat() (data-access permission isn't required just to see a
// file's metadata).
static __attribute__((unused)) int stat(const char* path, stat_t* out) {
    if (!gt_vfs_stat((char*) path, &out->st_size, &out->st_is_dir, &out->st_owner_uid, &out->st_mode)) {
        errno = ENOENT;
        return -1;
    }
    return 0;
}

#define F_GETFL 1
#define F_SETFL 2

// Real fcntl() (Faza I point 13, item 11) - F_GETFL answers with the
// real access mode this shim's own open() recorded for fd. F_SETFL is an
// honest "not supported" (-1), not a fake success - this kernel has no
// mutable file-status flag (O_NONBLOCK/O_APPEND) to actually change yet.
static __attribute__((unused)) int fcntl(int fd, int cmd) {
    if (cmd == F_GETFL) {
        if (fd < 0 || fd >= POSIX_MAX_FDS) {
            errno = EBADF;
            return -1;
        }
        return g_posix_fd_access[fd];
    }
    if (cmd == F_SETFL) {
        errno = EINVAL;
        return -1;
    }
    errno = EINVAL;
    return -1;
}

// --- Sockets (Faza I points 10/13) ---
//
// A real BSD-socket surface over the kernel's Socket object (syscalls
// 59-63/119-124, gt_socket_* in proc/gui_toolkit/socket.h): real
// struct sockaddr_in layout with network byte order, real AF_INET/
// SOCK_STREAM/SOCK_DGRAM values, fds that are kernel handles like
// open()'s. Stated limits: IPv4 only; flags must be 0; blocking calls
// wait at most the kernel's fixed bound and then fail with EAGAIN (no
// SO_RCVTIMEO/O_NONBLOCK); a failed connect() is always ECONNREFUSED
// (the kernel doesn't tell a RST from a timeout); listen()'s backlog is
// ignored (one pending connection at a time); no name resolution here -
// gt_dns_resolve()/gt_socket_tcp_connect() are the native path for that.

#define AF_INET 2
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define INADDR_ANY 0u
#define INADDR_NONE 0xFFFFFFFFu

typedef uint32_t socklen_t;
typedef uint16_t sa_family_t;
typedef uint16_t in_port_t;

struct in_addr {
    uint32_t s_addr;  // network byte order
};

struct sockaddr {
    sa_family_t sa_family;
    char sa_data[14];
};

struct sockaddr_in {
    sa_family_t sin_family;
    in_port_t sin_port;  // network byte order
    struct in_addr sin_addr;
    uint8_t sin_zero[8];
};

static __attribute__((unused)) uint16_t htons(uint16_t v) {
    return (uint16_t) ((v << 8) | (v >> 8));
}

static __attribute__((unused)) uint16_t ntohs(uint16_t v) {
    return htons(v);
}

static __attribute__((unused)) uint32_t htonl(uint32_t v) {
    return (v << 24) | ((v << 8) & 0x00FF0000u) | ((v >> 8) & 0x0000FF00u) | (v >> 24);
}

static __attribute__((unused)) uint32_t ntohl(uint32_t v) {
    return htonl(v);
}

// Dotted quad -> network-order address, INADDR_NONE if malformed.
static __attribute__((unused)) uint32_t inet_addr(const char* text) {
    uint32_t parts[4];
    int count = 0;
    int i = 0;
    while (count < 4) {
        if (text[i] < '0' || text[i] > '9') {
            return INADDR_NONE;
        }
        uint32_t value = 0;
        int digits = 0;
        while (text[i] >= '0' && text[i] <= '9') {
            value = value * 10 + (uint32_t) (text[i] - '0');
            digits = digits + 1;
            i = i + 1;
        }
        if (digits > 3 || value > 255) {
            return INADDR_NONE;
        }
        parts[count] = value;
        count = count + 1;
        if (count < 4) {
            if (text[i] != '.') {
                return INADDR_NONE;
            }
            i = i + 1;
        }
    }
    if (text[i] != '\0') {
        return INADDR_NONE;
    }
    return htonl((parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3]);
}

// sockaddr_in <-> the kernel's packed ip + host-order port.
static __attribute__((unused)) bool posix_sockaddr_unpack(const struct sockaddr* addr, socklen_t len, uint32_t* ip, uint16_t* port) {
    if (addr == NULL || len < sizeof(struct sockaddr_in) || addr->sa_family != AF_INET) {
        errno = addr != NULL && addr->sa_family != AF_INET ? EAFNOSUPPORT : EINVAL;
        return false;
    }
    const struct sockaddr_in* in = (const struct sockaddr_in*) addr;
    *ip = ntohl(in->sin_addr.s_addr);
    *port = ntohs(in->sin_port);
    return true;
}

static __attribute__((unused)) void posix_sockaddr_pack(uint32_t ip, uint16_t port, struct sockaddr* addr, socklen_t* len) {
    if (addr == NULL || len == NULL || *len < sizeof(struct sockaddr_in)) {
        return;
    }
    struct sockaddr_in* in = (struct sockaddr_in*) addr;
    in->sin_family = AF_INET;
    in->sin_port = htons(port);
    in->sin_addr.s_addr = htonl(ip);
    int i = 0;
    while (i < 8) {
        in->sin_zero[i] = 0;
        i = i + 1;
    }
    *len = sizeof(struct sockaddr_in);
}

static __attribute__((unused)) int socket(int domain, int type, int protocol) {
    if (domain != AF_INET) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) || protocol != 0) {
        errno = EINVAL;
        return -1;
    }
    int fd = gt_socket_create(type == SOCK_STREAM ? GT_SOCKET_STREAM : GT_SOCKET_DGRAM);
    if (fd < 0) {
        errno = EAGAIN;  // out of socket slots or handles
        return -1;
    }
    return fd;
}

static __attribute__((unused)) int bind(int fd, const struct sockaddr* addr, socklen_t len) {
    uint32_t ip;
    uint16_t port;
    if (!posix_sockaddr_unpack(addr, len, &ip, &port)) {
        return -1;
    }
    if (ip != INADDR_ANY) {
        errno = EINVAL;  // single-address host: only INADDR_ANY is meaningful
        return -1;
    }
    if (!gt_socket_bind(fd, port)) {
        errno = EADDRINUSE;
        return -1;
    }
    return 0;
}

static __attribute__((unused)) int listen(int fd, int backlog) {
    (void) backlog;
    if (!gt_socket_listen_on(fd)) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

// The kernel's accept() doesn't report the peer, so addr (if given)
// comes back zeroed with *len set - an honest "unknown", not a guess.
static __attribute__((unused)) int accept(int fd, struct sockaddr* addr, socklen_t* len) {
    int conn = gt_socket_accept(fd);
    if (conn < 0) {
        errno = EAGAIN;
        return -1;
    }
    posix_sockaddr_pack(0, 0, addr, len);
    return conn;
}

static __attribute__((unused)) int connect(int fd, const struct sockaddr* addr, socklen_t len) {
    uint32_t ip;
    uint16_t port;
    if (!posix_sockaddr_unpack(addr, len, &ip, &port)) {
        return -1;
    }
    if (!gt_socket_connect(fd, ip, port)) {
        errno = ECONNREFUSED;
        return -1;
    }
    return 0;
}

static __attribute__((unused)) int posix_socket_result(int n) {
    if (n == GT_SOCKET_TIMEOUT) {
        errno = EAGAIN;
        return -1;
    }
    if (n < 0) {
        errno = EBADF;
        return -1;
    }
    return n;
}

static __attribute__((unused)) int send(int fd, const void* buf, uint32_t len, int flags) {
    if (flags != 0) {
        errno = EOPNOTSUPP;
        return -1;
    }
    int n = (int) (int64_t) gt_syscall(61, (uint64_t) fd, (uint64_t) buf, (uint64_t) len);
    if (n < 0) {
        errno = EDESTADDRREQ;  // unconnected datagram socket, or a dead connection
        return -1;
    }
    return n;
}

static __attribute__((unused)) int recv(int fd, void* buf, uint32_t len, int flags) {
    if (flags != 0) {
        errno = EOPNOTSUPP;
        return -1;
    }
    return posix_socket_result(gt_socket_receive(fd, (uint8_t*) buf, len));
}

static __attribute__((unused)) int sendto(int fd, const void* buf, uint32_t len, int flags,
                                          const struct sockaddr* addr, socklen_t addr_len) {
    if (flags != 0) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (addr == NULL) {
        return send(fd, buf, len, 0);
    }
    uint32_t ip;
    uint16_t port;
    if (!posix_sockaddr_unpack(addr, addr_len, &ip, &port)) {
        return -1;
    }
    if (len > 1472) {
        errno = EMSGSIZE;
        return -1;
    }
    int n = gt_socket_sendto(fd, (const uint8_t*) buf, len, ip, port);
    if (n < 0) {
        errno = EBADF;
        return -1;
    }
    return n;
}

static __attribute__((unused)) int recvfrom(int fd, void* buf, uint32_t len, int flags,
                                            struct sockaddr* addr, socklen_t* addr_len) {
    if (flags != 0) {
        errno = EOPNOTSUPP;
        return -1;
    }
    uint32_t ip = 0;
    uint16_t port = 0;
    int n = posix_socket_result(gt_socket_recvfrom(fd, (uint8_t*) buf, len, &ip, &port));
    if (n >= 0) {
        posix_sockaddr_pack(ip, port, addr, addr_len);
    }
    return n;
}
