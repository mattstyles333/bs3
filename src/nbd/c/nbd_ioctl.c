/* Minimal Linux 6.8+ /dev/nbdX ioctl & AF_UNIX socketpair shim for BS3.
 * Zero external C library dependencies.
 * Compiled strictly with:
 *   -std=c11 -Wall -Wextra -Werror -Wshadow -Wconversion -Wsign-conversion
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <arpa/inet.h>
#include <linux/fs.h>
#include <linux/nbd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

/* Userspace NBD transmission flag for WRITE_ZEROES (gap bit 6 in <linux/nbd.h>). */
#ifndef NBD_FLAG_SEND_WRITE_ZEROES
#define NBD_FLAG_SEND_WRITE_ZEROES (1u << 6)
#endif

/* Compile-time ABI assertions against Linux UAPI <linux/nbd.h>. */
_Static_assert(NBD_SET_SOCK == _IO(0xab, 0), "NBD_SET_SOCK mismatch");
_Static_assert(NBD_SET_BLKSIZE == _IO(0xab, 1), "NBD_SET_BLKSIZE mismatch");
_Static_assert(NBD_DO_IT == _IO(0xab, 3), "NBD_DO_IT mismatch");
_Static_assert(NBD_CLEAR_SOCK == _IO(0xab, 4), "NBD_CLEAR_SOCK mismatch");
_Static_assert(NBD_CLEAR_QUE == _IO(0xab, 5), "NBD_CLEAR_QUE mismatch");
_Static_assert(NBD_SET_SIZE_BLOCKS == _IO(0xab, 7), "NBD_SET_SIZE_BLOCKS mismatch");
_Static_assert(NBD_DISCONNECT == _IO(0xab, 8), "NBD_DISCONNECT mismatch");
_Static_assert(NBD_SET_TIMEOUT == _IO(0xab, 9), "NBD_SET_TIMEOUT mismatch");
_Static_assert(NBD_SET_FLAGS == _IO(0xab, 10), "NBD_SET_FLAGS mismatch");

_Static_assert(NBD_FLAG_HAS_FLAGS == (1 << 0), "NBD_FLAG_HAS_FLAGS mismatch");
_Static_assert(NBD_FLAG_READ_ONLY == (1 << 1), "NBD_FLAG_READ_ONLY mismatch");
_Static_assert(NBD_FLAG_SEND_FLUSH == (1 << 2), "NBD_FLAG_SEND_FLUSH mismatch");
_Static_assert(NBD_FLAG_SEND_FUA == (1 << 3), "NBD_FLAG_SEND_FUA mismatch");
_Static_assert(NBD_FLAG_SEND_TRIM == (1 << 5), "NBD_FLAG_SEND_TRIM mismatch");
_Static_assert(NBD_FLAG_SEND_WRITE_ZEROES == (1u << 6), "NBD_FLAG_SEND_WRITE_ZEROES mismatch");
_Static_assert(NBD_FLAG_CAN_MULTI_CONN == (1 << 8), "NBD_FLAG_CAN_MULTI_CONN mismatch");

#define BS3_NBD_SOCK_BUF_BYTES (4 * 1024 * 1024)

#define BS3_NBD_SIMPLE_REPLY_MAGIC 0x67446698u

static const uint32_t BS3_NBD_ALLOWED_FLAGS =
    (uint32_t)NBD_FLAG_HAS_FLAGS |
    (uint32_t)NBD_FLAG_READ_ONLY |
    (uint32_t)NBD_FLAG_SEND_FLUSH |
    (uint32_t)NBD_FLAG_SEND_FUA |
    (uint32_t)NBD_FLAG_SEND_TRIM |
    (uint32_t)NBD_FLAG_SEND_WRITE_ZEROES |
    (uint32_t)NBD_FLAG_CAN_MULTI_CONN;

static _Thread_local int g_last_errno = 0;

static int fail_errno(int e) {
    g_last_errno = e > 0 ? e : EIO;
    errno = g_last_errno;
    return -1;
}

/* Enables TCP_NODELAY on TCP sockets. Non-TCP sockets (e.g. AF_UNIX) fail with
 * ENOPROTOOPT/EOPNOTSUPP and are treated as a successful no-op. */
static int enable_tcp_nodelay(int fd) {
    int yes = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, (socklen_t)sizeof(yes)) != 0) {
        if (errno == ENOPROTOOPT || errno == EOPNOTSUPP || errno == ENOTSUP) {
            return 0;
        }
        return fail_errno(errno);
    }
    return 0;
}

static int valid_geometry(uint32_t blksize, uint64_t size_bytes) {
    if (blksize < 512u || blksize > 4096u) {
        return 0;
    }
    if ((blksize & (blksize - 1u)) != 0u) {
        return 0;
    }
    if (size_bytes == 0u || size_bytes > (uint64_t)INT64_MAX) {
        return 0;
    }
    if ((size_bytes % (uint64_t)blksize) != 0u) {
        return 0;
    }
    if ((size_bytes / (uint64_t)blksize) > (uint64_t)ULONG_MAX) {
        return 0;
    }
    return 1;
}

int bs3_nbd_last_errno(void) {
    return g_last_errno;
}

/* Runtime verification of <linux/nbd.h> ioctl and flag constants. Returns 0 on match. */
int bs3_nbd_abi_check(void) {
    if (NBD_SET_SOCK != _IO(0xab, 0) ||
        NBD_SET_BLKSIZE != _IO(0xab, 1) ||
        NBD_DO_IT != _IO(0xab, 3) ||
        NBD_CLEAR_SOCK != _IO(0xab, 4) ||
        NBD_CLEAR_QUE != _IO(0xab, 5) ||
        NBD_SET_SIZE_BLOCKS != _IO(0xab, 7) ||
        NBD_DISCONNECT != _IO(0xab, 8) ||
        NBD_SET_TIMEOUT != _IO(0xab, 9) ||
        NBD_SET_FLAGS != _IO(0xab, 10)) {
        return fail_errno(EINVAL);
    }
    if (NBD_FLAG_HAS_FLAGS != 1 ||
        NBD_FLAG_READ_ONLY != 2 ||
        NBD_FLAG_SEND_FLUSH != 4 ||
        NBD_FLAG_SEND_FUA != 8 ||
        NBD_FLAG_SEND_TRIM != 32 ||
        NBD_FLAG_SEND_WRITE_ZEROES != 64u ||
        NBD_FLAG_CAN_MULTI_CONN != 256) {
        return fail_errno(EINVAL);
    }
    g_last_errno = 0;
    return 0;
}

/* Creates an AF_UNIX SOCK_STREAM | SOCK_CLOEXEC socketpair with sized send/recv buffers.
 * Writes `int fds[2]` (kernel fd, server fd) into `out_fds` via memcpy. */
int bs3_nbd_socketpair(uint8_t *out_fds, size_t len) {
    if (out_fds == NULL || len < 2u * sizeof(int)) {
        return fail_errno(EINVAL);
    }

    int fds[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
        return fail_errno(errno);
    }

    int buf_bytes = BS3_NBD_SOCK_BUF_BYTES;
    (void)setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_bytes, (socklen_t)sizeof(buf_bytes));
    (void)setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &buf_bytes, (socklen_t)sizeof(buf_bytes));
    (void)setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &buf_bytes, (socklen_t)sizeof(buf_bytes));
    (void)setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_bytes, (socklen_t)sizeof(buf_bytes));

    memcpy(out_fds, fds, sizeof(fds));
    g_last_errno = 0;
    return 0;
}

/* Opens a /dev/nbdX node with O_RDWR | O_CLOEXEC, rejecting empty or embedded-NUL paths. */
int bs3_nbd_open_dev(const uint8_t *path, size_t path_len) {
    if (path == NULL || path_len == 0u) {
        return fail_errno(EINVAL);
    }
    if (path_len >= PATH_MAX) {
        return fail_errno(ENAMETOOLONG);
    }
    if (memchr(path, '\0', path_len) != NULL) {
        return fail_errno(EINVAL);
    }

    char cpath[PATH_MAX];
    memcpy(cpath, path, path_len);
    cpath[path_len] = '\0';

    int fd = open(cpath, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return fail_errno(errno);
    }
    g_last_errno = 0;
    return fd;
}

/* Validates geometry and allowlisted flags, then configures the kernel NBD device. */
int bs3_nbd_configure(int dev_fd, uint32_t blksize, uint64_t size_bytes, uint32_t nbd_flags, uint32_t timeout_s) {
    if (dev_fd < 0) {
        return fail_errno(EBADF);
    }
    if (!valid_geometry(blksize, size_bytes)) {
        return fail_errno(EINVAL);
    }
    if ((nbd_flags & ~BS3_NBD_ALLOWED_FLAGS) != 0u) {
        return fail_errno(EINVAL);
    }

    unsigned long blocks = (unsigned long)(size_bytes / (uint64_t)blksize);

    if (ioctl(dev_fd, NBD_SET_BLKSIZE, (unsigned long)blksize) < 0) {
        return fail_errno(errno);
    }
    if (ioctl(dev_fd, NBD_SET_SIZE_BLOCKS, blocks) < 0) {
        return fail_errno(errno);
    }
    if (ioctl(dev_fd, NBD_SET_FLAGS, (unsigned long)nbd_flags) < 0) {
        return fail_errno(errno);
    }
    if (ioctl(dev_fd, NBD_SET_TIMEOUT, (unsigned long)timeout_s) < 0) {
        return fail_errno(errno);
    }
    int ro = ((nbd_flags & (uint32_t)NBD_FLAG_READ_ONLY) != 0u) ? 1 : 0;
    if (ioctl(dev_fd, BLKROSET, &ro) < 0) {
        return fail_errno(errno);
    }

    g_last_errno = 0;
    return 0;
}

/* Attaches a kernel-end socket fd to the NBD device via NBD_SET_SOCK. */
int bs3_nbd_add_sock(int dev_fd, int kernel_sock_fd) {
    if (dev_fd < 0 || kernel_sock_fd < 0) {
        return fail_errno(EBADF);
    }
    if (ioctl(dev_fd, NBD_SET_SOCK, (unsigned long)(unsigned int)kernel_sock_fd) < 0) {
        return fail_errno(errno);
    }
    g_last_errno = 0;
    return 0;
}

/* Blocks in kernel NBD_DO_IT until disconnected. Returns exact errno without swallowing EINTR. */
int bs3_nbd_do_it(int dev_fd) {
    if (dev_fd < 0) {
        return fail_errno(EBADF);
    }
    if (ioctl(dev_fd, NBD_DO_IT, 0) < 0) {
        return fail_errno(errno);
    }
    g_last_errno = 0;
    return 0;
}

/* Updates device size in blocks via NBD_SET_SIZE_BLOCKS (online grow). */
int bs3_nbd_set_size(int dev_fd, uint32_t blksize, uint64_t size_bytes) {
    if (dev_fd < 0) {
        return fail_errno(EBADF);
    }
    if (!valid_geometry(blksize, size_bytes)) {
        return fail_errno(EINVAL);
    }
    unsigned long blocks = (unsigned long)(size_bytes / (uint64_t)blksize);
    if (ioctl(dev_fd, NBD_SET_SIZE_BLOCKS, blocks) < 0) {
        return fail_errno(errno);
    }
    g_last_errno = 0;
    return 0;
}

/* Requests kernel disconnect and clears queue and socket bindings. */
int bs3_nbd_disconnect(int dev_fd) {
    if (dev_fd < 0) {
        return fail_errno(EBADF);
    }
    int first_err = 0;
    if (ioctl(dev_fd, NBD_DISCONNECT, 0) < 0 && first_err == 0) {
        first_err = errno;
    }
    if (ioctl(dev_fd, NBD_CLEAR_QUE, 0) < 0 && first_err == 0) {
        first_err = errno;
    }
    if (ioctl(dev_fd, NBD_CLEAR_SOCK, 0) < 0 && first_err == 0) {
        first_err = errno;
    }
    if (first_err != 0) {
        return fail_errno(first_err);
    }
    g_last_errno = 0;
    return 0;
}

/* Closes a file descriptor cleanly (negative fds are a no-op). */
int bs3_nbd_close_fd(int fd) {
    if (fd < 0) {
        g_last_errno = 0;
        return 0;
    }
    if (close(fd) != 0) {
        return fail_errno(errno);
    }
    g_last_errno = 0;
    return 0;
}

/* Sends the 16-byte NBD simple reply header plus optional payload in one sendmsg()
 * syscall, retrying on EINTR and partial writes until all bytes are transmitted. */
int bs3_nbd_sock_send_reply(int fd, uint32_t error_code, uint64_t handle,
                            const uint8_t *payload, size_t payload_len) {
    if (fd < 0) {
        return fail_errno(EBADF);
    }
    if (payload == NULL && payload_len > 0u) {
        return fail_errno(EINVAL);
    }
    uint8_t hdr[16];
    hdr[0] = (uint8_t)((BS3_NBD_SIMPLE_REPLY_MAGIC >> 24) & 0xffu);
    hdr[1] = (uint8_t)((BS3_NBD_SIMPLE_REPLY_MAGIC >> 16) & 0xffu);
    hdr[2] = (uint8_t)((BS3_NBD_SIMPLE_REPLY_MAGIC >> 8) & 0xffu);
    hdr[3] = (uint8_t)(BS3_NBD_SIMPLE_REPLY_MAGIC & 0xffu);
    hdr[4] = (uint8_t)((error_code >> 24) & 0xffu);
    hdr[5] = (uint8_t)((error_code >> 16) & 0xffu);
    hdr[6] = (uint8_t)((error_code >> 8) & 0xffu);
    hdr[7] = (uint8_t)(error_code & 0xffu);
    hdr[8] = (uint8_t)((handle >> 56) & 0xffu);
    hdr[9] = (uint8_t)((handle >> 48) & 0xffu);
    hdr[10] = (uint8_t)((handle >> 40) & 0xffu);
    hdr[11] = (uint8_t)((handle >> 32) & 0xffu);
    hdr[12] = (uint8_t)((handle >> 24) & 0xffu);
    hdr[13] = (uint8_t)((handle >> 16) & 0xffu);
    hdr[14] = (uint8_t)((handle >> 8) & 0xffu);
    hdr[15] = (uint8_t)(handle & 0xffu);

    size_t hdr_off = 0u;
    size_t pay_off = 0u;
    size_t remaining = 16u + payload_len;
    while (remaining > 0u) {
        struct iovec iov[2];
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        if (hdr_off < 16u) {
            iov[0].iov_base = hdr + hdr_off;
            iov[0].iov_len = 16u - hdr_off;
            if (payload_len > pay_off) {
                iov[1].iov_base = (void *)(payload + pay_off);
                iov[1].iov_len = payload_len - pay_off;
                msg.msg_iovlen = 2u;
            } else {
                msg.msg_iovlen = 1u;
            }
        } else {
            iov[0].iov_base = (void *)(payload + pay_off);
            iov[0].iov_len = payload_len - pay_off;
            msg.msg_iovlen = 1u;
        }
        msg.msg_iov = iov;
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return fail_errno(errno);
        }
        if (n == 0) {
            return fail_errno(EPIPE);
        }
        size_t sent = (size_t)n;
        if (hdr_off < 16u) {
            size_t hleft = 16u - hdr_off;
            if (sent < hleft) {
                hdr_off += sent;
            } else {
                hdr_off = 16u;
                pay_off = sent - hleft;
            }
        } else {
            pay_off += sent;
        }
        remaining -= sent;
    }
    g_last_errno = 0;
    return 0;
}

/* Writes all `len` bytes to `fd` with MSG_NOSIGNAL, retrying on EINTR. */
int bs3_nbd_sock_send_all(int fd, const uint8_t *buf, size_t len) {
    if (fd < 0) {
        return fail_errno(EBADF);
    }
    if (buf == NULL && len > 0u) {
        return fail_errno(EINVAL);
    }
    size_t off = 0u;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return fail_errno(errno);
        }
        if (n == 0) {
            return fail_errno(EPIPE);
        }
        off += (size_t)n;
    }
    g_last_errno = 0;
    return 0;
}

/* Reads up to `len` bytes from `fd`, retrying on EINTR. Returns 0 on EOF, -1 on error. */
long long bs3_nbd_sock_recv_some(int fd, uint8_t *buf, size_t len) {
    if (fd < 0) {
        return (long long)fail_errno(EBADF);
    }
    if (len == 0u) {
        g_last_errno = 0;
        return 0;
    }
    if (buf == NULL) {
        return (long long)fail_errno(EINVAL);
    }
    ssize_t n;
    do {
        n = recv(fd, buf, len, 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        return (long long)fail_errno(errno);
    }
    g_last_errno = 0;
    return (long long)n;
}


/* Sets send and receive timeouts on a socket so blocking userspace NBD loops
 * can observe the server stop flag. Returns 0 or -1 with errno. */
int bs3_nbd_sock_set_timeout(int fd, int timeout_ms) {
    if (fd < 0) {
        return fail_errno(EBADF);
    }
    if (timeout_ms < 0) {
        return fail_errno(EINVAL);
    }
    struct timeval tv;
    tv.tv_sec = (time_t)(timeout_ms / 1000);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000) * 1000);
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, (socklen_t)sizeof(tv)) != 0) {
        return fail_errno(errno);
    }
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, (socklen_t)sizeof(tv)) != 0) {
        return fail_errno(errno);
    }
    g_last_errno = 0;
    return 0;
}

/* Validates and copies a filesystem Unix socket path plus its sockaddr_un. */
static int make_unix_addr(const uint8_t *path_bytes, size_t len, char *path_out,
                          size_t path_cap, struct sockaddr_un *addr_out) {
    if (path_bytes == NULL || len == 0u) {
        return fail_errno(EINVAL);
    }
    if (memchr(path_bytes, '\0', len) != NULL) {
        return fail_errno(EINVAL);
    }
    if (len >= sizeof(addr_out->sun_path)) {
        return fail_errno(ENAMETOOLONG);
    }
    if (path_out == NULL || path_cap < sizeof(addr_out->sun_path)) {
        return fail_errno(EINVAL);
    }
    memset(addr_out, 0, sizeof(*addr_out));
    addr_out->sun_family = (sa_family_t)AF_UNIX;
    memcpy(addr_out->sun_path, path_bytes, len);
    addr_out->sun_path[len] = '\0';
    memcpy(path_out, path_bytes, len);
    path_out[len] = '\0';
    return 0;
}

/* Sets the mode on an O_PATH fd's inode via /proc without following path symlinks. */
static int set_socket_mode(int pfd, mode_t mode) {
    char proc[64];
    static const char prefix[] = "/proc/self/fd/";
    size_t prefix_len = sizeof(prefix) - 1u;
    memcpy(proc, prefix, prefix_len);
    char digits[24];
    size_t nd = 0u;
    unsigned int v = (unsigned int)pfd;
    if (v == 0u) {
        digits[nd++] = '0';
    }
    while (v > 0u && nd < sizeof(digits)) {
        digits[nd++] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    }
    if (prefix_len + nd + 1u > sizeof(proc)) {
        return fail_errno(ENAMETOOLONG);
    }
    for (size_t i = 0u; i < nd; i++) {
        proc[prefix_len + i] = digits[nd - 1u - i];
    }
    proc[prefix_len + nd] = '\0';
    if (chmod(proc, mode) != 0) {
        return fail_errno(errno);
    }
    return 0;
}

static _Atomic unsigned long g_tmp_seq = 0u;

/* Splits a validated Unix socket path into its parent directory and basename.
 * Rejects empty paths, trailing slashes, and "." / ".." basenames. */
static int split_unix_path(const char *path, char *parent_out, size_t parent_cap,
                           char *base_out, size_t base_cap) {
    size_t len = strlen(path);
    if (len == 0u || path[len - 1u] == '/') {
        return fail_errno(EINVAL);
    }
    const char *slash = strrchr(path, '/');
    const char *base = slash != NULL ? slash + 1 : path;
    size_t base_len = strlen(base);
    if (base_len == 0u || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        return fail_errno(EINVAL);
    }
    if (base_len + 1u > base_cap) {
        return fail_errno(ENAMETOOLONG);
    }
    memcpy(base_out, base, base_len + 1u);
    if (slash == NULL) {
        if (parent_cap < 2u) {
            return fail_errno(ENAMETOOLONG);
        }
        parent_out[0] = '.';
        parent_out[1] = '\0';
    } else {
        size_t parent_len = (size_t)(slash - path);
        if (parent_len == 0u) {
            if (parent_cap < 2u) {
                return fail_errno(ENAMETOOLONG);
            }
            parent_out[0] = '/';
            parent_out[1] = '\0';
        } else {
            if (parent_len + 1u > parent_cap) {
                return fail_errno(ENAMETOOLONG);
            }
            memcpy(parent_out, path, parent_len);
            parent_out[parent_len] = '\0';
        }
    }
    return 0;
}

/* Joins parent directory and basename into out, avoiding a doubled slash. */
static int join_unix_path(const char *parent, const char *base, char *out, size_t cap) {
    if (cap == 0u) {
        return fail_errno(EINVAL);
    }
    size_t plen = strlen(parent);
    size_t blen = strlen(base);
    const char *sep = (plen > 0u && parent[plen - 1u] == '/') ? "" : "/";
    size_t slen = strlen(sep);
    if (plen > cap - 1u || slen > cap - 1u - plen || blen > cap - 1u - plen - slen) {
        return fail_errno(ENAMETOOLONG);
    }
    memcpy(out, parent, plen);
    memcpy(out + plen, sep, slen);
    memcpy(out + plen + slen, base, blen);
    out[plen + slen + blen] = '\0';
    return 0;
}

/* Acquires an exclusive flock on the parent directory fd, retrying EINTR. */
static int lock_dir_exclusive(int dirfd) {
    for (;;) {
        if (flock(dirfd, LOCK_EX) == 0) {
            return 0;
        }
        if (errno != EINTR) {
            return fail_errno(errno);
        }
    }
}

static void release_dir_lock(int dirfd) {
    (void)flock(dirfd, LOCK_UN);
    (void)close(dirfd);
}

/* Nonblocking connect probe: 0 = live/occupied, 1 = stale (ECONNREFUSED),
 * 2 = gone (ENOENT), -1 = probe error with g_last_errno set. */
static int probe_unix_socket(const struct sockaddr_un *addr) {
    int pfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (pfd < 0) {
        (void)fail_errno(errno);
        return -1;
    }
    int pr = connect(pfd, (const struct sockaddr *)addr, (socklen_t)sizeof(*addr));
    int pe = pr == 0 ? 0 : errno;
    (void)close(pfd);
    if (pr == 0 || pe == EINPROGRESS || pe == EAGAIN) {
        return 0;
    }
    if (pe == ECONNREFUSED) {
        return 1;
    }
    if (pe == ENOENT) {
        return 2;
    }
    return 0;
}

/* Applies mode to the socket at `name` relative to dirfd after verifying that the
 * opened O_PATH inode is still the expected socket. */
static int apply_socket_mode_at(int dirfd, const char *name, int safe_mode,
                                const struct stat *expected) {
    int pfd = openat(dirfd, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (pfd < 0) {
        return fail_errno(errno);
    }
    struct stat held;
    if (fstat(pfd, &held) != 0) {
        int e = errno;
        (void)close(pfd);
        return fail_errno(e);
    }
    if (!S_ISSOCK(held.st_mode) || held.st_dev != expected->st_dev ||
        held.st_ino != expected->st_ino) {
        (void)close(pfd);
        return fail_errno(EADDRINUSE);
    }
    int rc = set_socket_mode(pfd, (mode_t)safe_mode);
    int e = rc == 0 ? 0 : g_last_errno;
    (void)close(pfd);
    if (rc != 0) {
        return fail_errno(e);
    }
    return 0;
}

/* Clears an existing target path during publish under the directory flock.
 * Returns 0 when the target is gone/stale and may be retried, or -1 with
 * EADDRINUSE/errno when a live listener or non-socket path occupies it. */
static int clear_stale_unix_target(int dirfd, const char *base,
                                   const struct sockaddr_un *full_addr) {
    struct stat st;
    if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) {
            return 0;
        }
        return fail_errno(errno);
    }
    if (!S_ISSOCK(st.st_mode)) {
        return fail_errno(EADDRINUSE);
    }
    int pr = probe_unix_socket(full_addr);
    if (pr < 0) {
        return -1;
    }
    if (pr == 0) {
        return fail_errno(EADDRINUSE);
    }
    if (pr == 2) {
        return 0;
    }
    struct stat st2;
    if (fstatat(dirfd, base, &st2, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) {
            return 0;
        }
        return fail_errno(errno);
    }
    if (!S_ISSOCK(st2.st_mode) || st2.st_dev != st.st_dev || st2.st_ino != st.st_ino) {
        return fail_errno(EADDRINUSE);
    }
    if (unlinkat(dirfd, base, 0) != 0 && errno != ENOENT) {
        return fail_errno(errno);
    }
    return 0;
}

/* Binds a unique sibling temp socket, chmods it, calls listen() BEFORE publishing
 * it via linkat(dirfd, tmp, dirfd, base), then unlinks the temp name. Returns 0
 * on success, -2 when the caller should fall back to direct bind under the same
 * directory flock, or -1 on error with g_last_errno set. */
static int listen_via_temp_link(int fd, int dirfd, const char *parent,
                                const char *base, const struct sockaddr_un *full_addr,
                                int safe_mode, struct stat *bound_out) {
    char tmp_base[64];
    char tmp_path[sizeof(full_addr->sun_path)];
    char tmp_verified[sizeof(full_addr->sun_path)];
    struct sockaddr_un tmp_addr;
    int bound = 0;
    for (unsigned int attempt = 0u; attempt < 16u; attempt++) {
        unsigned long seq = atomic_fetch_add_explicit(&g_tmp_seq, 1u, memory_order_relaxed);
        int n = snprintf(tmp_base, sizeof(tmp_base), ".bs3-nbd.%ld.%lu.sock",
                         (long)getpid(), seq);
        if (n <= 0 || (size_t)n >= sizeof(tmp_base)) {
            return -2;
        }
        if (join_unix_path(parent, tmp_base, tmp_path, sizeof(tmp_path)) != 0) {
            return -2;
        }
        if (strlen(tmp_path) >= sizeof(full_addr->sun_path)) {
            return -2;
        }
        if (make_unix_addr((const uint8_t *)tmp_path, strlen(tmp_path), tmp_verified,
                           sizeof(tmp_verified), &tmp_addr) != 0) {
            int e = g_last_errno;
            if (e == ENAMETOOLONG) {
                return -2;
            }
            return -1;
        }
        if (bind(fd, (const struct sockaddr *)&tmp_addr, (socklen_t)sizeof(tmp_addr)) == 0) {
            bound = 1;
            break;
        }
        int be = errno;
        if (be != EADDRINUSE) {
            return fail_errno(be);
        }
    }
    if (!bound) {
        return -2;
    }

    struct stat tmp_st;
    if (fstatat(dirfd, tmp_base, &tmp_st, AT_SYMLINK_NOFOLLOW) != 0) {
        int e = errno;
        (void)unlinkat(dirfd, tmp_base, 0);
        return fail_errno(e);
    }
    if (!S_ISSOCK(tmp_st.st_mode)) {
        (void)unlinkat(dirfd, tmp_base, 0);
        return fail_errno(EADDRINUSE);
    }
    if (apply_socket_mode_at(dirfd, tmp_base, safe_mode, &tmp_st) != 0) {
        int e = g_last_errno;
        (void)unlinkat(dirfd, tmp_base, 0);
        return fail_errno(e);
    }
    if (listen(fd, 128) != 0) {
        int e = errno;
        (void)unlinkat(dirfd, tmp_base, 0);
        return fail_errno(e);
    }

    int linked = 0;
    for (int link_attempt = 0; link_attempt < 2 && !linked; link_attempt++) {
        if (linkat(dirfd, tmp_base, dirfd, base, 0) == 0) {
            linked = 1;
            break;
        }
        int le = errno;
        if (le == EEXIST) {
            if (clear_stale_unix_target(dirfd, base, full_addr) != 0) {
                int e = g_last_errno;
                (void)unlinkat(dirfd, tmp_base, 0);
                return fail_errno(e);
            }
            continue;
        }
        if (le == EPERM || le == EOPNOTSUPP || le == EXDEV || le == ENOSYS) {
            (void)unlinkat(dirfd, tmp_base, 0);
            return -2;
        }
        (void)unlinkat(dirfd, tmp_base, 0);
        return fail_errno(le);
    }
    if (!linked) {
        (void)unlinkat(dirfd, tmp_base, 0);
        return fail_errno(EADDRINUSE);
    }
    (void)unlinkat(dirfd, tmp_base, 0);
    struct stat st;
    if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return fail_errno(errno);
    }
    if (!S_ISSOCK(st.st_mode)) {
        return fail_errno(EADDRINUSE);
    }
    *bound_out = st;
    return 0;
}

/* Fallback direct bind for filesystems that cannot hard-link sockets. Runs under
 * the parent-directory flock, probes stale targets, chmods, then listens before
 * the caller releases the flock. */
static int listen_direct_locked(int fd, int dirfd, const char *base,
                                const struct sockaddr_un *full_addr, int safe_mode,
                                struct stat *bound_out) {
    int bound = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (bind(fd, (const struct sockaddr *)full_addr, (socklen_t)sizeof(*full_addr)) == 0) {
            bound = 1;
            break;
        }
        int be = errno;
        if (be != EADDRINUSE) {
            return fail_errno(be);
        }
        if (clear_stale_unix_target(dirfd, base, full_addr) != 0) {
            return -1;
        }
    }
    if (!bound) {
        return fail_errno(EADDRINUSE);
    }
    struct stat st;
    if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return fail_errno(errno);
    }
    if (!S_ISSOCK(st.st_mode)) {
        return fail_errno(EADDRINUSE);
    }
    if (apply_socket_mode_at(dirfd, base, safe_mode, &st) != 0) {
        return -1;
    }
    if (listen(fd, 128) != 0) {
        return fail_errno(errno);
    }
    *bound_out = st;
    return 0;
}

/* Binds, chmods, and listens on a non-blocking AF_UNIX stream socket.
 * Serialized by an exclusive flock on the parent directory: startup either
 * listens before publishing via linkat (atomic 0600 listening socket) or falls
 * back to direct bind under the same lock. Refuses to displace a live listener
 * or any non-socket path; only a verified stale socket (ECONNREFUSED) is replaced.
 * Writes the bound socket's (dev, ino) as two native uint64_t values into out_id. */
int bs3_nbd_unix_listen(const uint8_t *path_bytes, size_t len, int mode,
                        uint8_t *out_id, size_t out_id_len) {
    if (out_id == NULL || out_id_len < 2u * sizeof(uint64_t)) {
        return fail_errno(EINVAL);
    }
    struct sockaddr_un addr;
    char path[sizeof(addr.sun_path)];
    if (make_unix_addr(path_bytes, len, path, sizeof(path), &addr) != 0) {
        return -1;
    }
    char parent[sizeof(addr.sun_path)];
    char base[sizeof(addr.sun_path)];
    if (split_unix_path(path, parent, sizeof(parent), base, sizeof(base)) != 0) {
        return -1;
    }
    int dirfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) {
        return fail_errno(errno);
    }
    if (lock_dir_exclusive(dirfd) != 0) {
        int e = g_last_errno;
        release_dir_lock(dirfd);
        return fail_errno(e);
    }
    int safe_mode = mode & 0777;
    if (safe_mode == 0) {
        safe_mode = 0600;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        int e = errno;
        release_dir_lock(dirfd);
        return fail_errno(e);
    }
    struct stat bound;
    int rc = listen_via_temp_link(fd, dirfd, parent, base, &addr, safe_mode, &bound);
    if (rc == -2) {
        (void)close(fd);
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) {
            int e = errno;
            release_dir_lock(dirfd);
            return fail_errno(e);
        }
        rc = listen_direct_locked(fd, dirfd, base, &addr, safe_mode, &bound);
    }
    if (rc != 0) {
        int e = g_last_errno;
        (void)close(fd);
        release_dir_lock(dirfd);
        return fail_errno(e);
    }
    struct stat final_st;
    if (fstatat(dirfd, base, &final_st, AT_SYMLINK_NOFOLLOW) != 0) {
        int e = errno;
        (void)close(fd);
        release_dir_lock(dirfd);
        return fail_errno(e);
    }
    if (!S_ISSOCK(final_st.st_mode)) {
        (void)close(fd);
        release_dir_lock(dirfd);
        return fail_errno(EADDRINUSE);
    }
    bound = final_st;
    release_dir_lock(dirfd);

    uint64_t dev = (uint64_t)bound.st_dev;
    uint64_t ino = (uint64_t)bound.st_ino;
    memcpy(out_id, &dev, sizeof(dev));
    memcpy(out_id + sizeof(dev), &ino, sizeof(ino));
    g_last_errno = 0;
    return fd;
}

/* Unlinks path only when it is a socket with the recorded (dev, ino), serialized
 * by the parent-directory flock. Missing or non-matching paths are a successful no-op. */
int bs3_nbd_unix_unlink_owned(const uint8_t *path_bytes, size_t len,
                              uint64_t dev, uint64_t ino) {
    struct sockaddr_un addr;
    char path[sizeof(addr.sun_path)];
    if (make_unix_addr(path_bytes, len, path, sizeof(path), &addr) != 0) {
        return -1;
    }
    char parent[sizeof(addr.sun_path)];
    char base[sizeof(addr.sun_path)];
    if (split_unix_path(path, parent, sizeof(parent), base, sizeof(base)) != 0) {
        return -1;
    }
    int dirfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) {
        if (errno == ENOENT) {
            g_last_errno = 0;
            return 0;
        }
        return fail_errno(errno);
    }
    if (lock_dir_exclusive(dirfd) != 0) {
        int e = g_last_errno;
        release_dir_lock(dirfd);
        return fail_errno(e);
    }
    int rc = 0;
    struct stat st;
    if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT) {
            rc = fail_errno(errno);
        }
    } else if (S_ISSOCK(st.st_mode) &&
               (uint64_t)st.st_dev == dev && (uint64_t)st.st_ino == ino) {
        if (unlinkat(dirfd, base, 0) != 0 && errno != ENOENT) {
            rc = fail_errno(errno);
        }
    }
    release_dir_lock(dirfd);
    if (rc != 0) {
        return rc;
    }
    g_last_errno = 0;
    return 0;
}

/* Binds and listens on a numeric IPv4/IPv6 TCP address. Empty host binds INADDR_ANY. */
int bs3_nbd_tcp_listen(const uint8_t *host_bytes, size_t host_len, uint16_t port, int backlog) {
    if (host_bytes == NULL && host_len > 0u) {
        return fail_errno(EINVAL);
    }
    if (host_len >= 64u) {
        return fail_errno(EINVAL);
    }
    if (host_len > 0u && memchr(host_bytes, '\0', host_len) != NULL) {
        return fail_errno(EINVAL);
    }
    char host[64];
    memcpy(host, host_bytes, host_len);
    host[host_len] = '\0';

    int family = AF_INET;
    struct in_addr v4;
    struct in6_addr v6;
    if (host_len == 0u) {
        v4.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, host, &v4) == 1) {
        family = AF_INET;
    } else if (inet_pton(AF_INET6, host, &v6) == 1) {
        family = AF_INET6;
    } else {
        return fail_errno(EINVAL);
    }

    int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return fail_errno(errno);
    }
    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, (socklen_t)sizeof(yes)) != 0) {
        int e = errno;
        (void)close(fd);
        return fail_errno(e);
    }
    if (enable_tcp_nodelay(fd) != 0) {
        int e = g_last_errno;
        (void)close(fd);
        return fail_errno(e);
    }

    if (family == AF_INET) {
        struct sockaddr_in addr4;
        memset(&addr4, 0, sizeof(addr4));
        addr4.sin_family = (sa_family_t)AF_INET;
        addr4.sin_port = htons(port);
        addr4.sin_addr = v4;
        if (bind(fd, (struct sockaddr *)&addr4, (socklen_t)sizeof(addr4)) != 0) {
            int e = errno;
            (void)close(fd);
            return fail_errno(e);
        }
    } else {
        struct sockaddr_in6 addr6;
        memset(&addr6, 0, sizeof(addr6));
        addr6.sin6_family = (sa_family_t)AF_INET6;
        addr6.sin6_port = htons(port);
        addr6.sin6_addr = v6;
        if (bind(fd, (struct sockaddr *)&addr6, (socklen_t)sizeof(addr6)) != 0) {
            int e = errno;
            (void)close(fd);
            return fail_errno(e);
        }
    }

    int safe_backlog = backlog;
    if (safe_backlog <= 0) {
        safe_backlog = 128;
    }
    if (listen(fd, safe_backlog) != 0) {
        int e = errno;
        (void)close(fd);
        return fail_errno(e);
    }
    g_last_errno = 0;
    return fd;
}

/* Returns the bound local TCP port for a listening socket. */
int bs3_nbd_tcp_local_port(int fd) {
    if (fd < 0) {
        return fail_errno(EBADF);
    }
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    socklen_t slen = (socklen_t)sizeof(ss);
    if (getsockname(fd, (struct sockaddr *)&ss, &slen) != 0) {
        return fail_errno(errno);
    }
    int port = -1;
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in *a4 = (const struct sockaddr_in *)(const void *)&ss;
        port = (int)ntohs(a4->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)(const void *)&ss;
        port = (int)ntohs(a6->sin6_port);
    } else {
        return fail_errno(EAFNOSUPPORT);
    }
    g_last_errno = 0;
    return port;
}

/* Polls a listening socket for up to timeout_ms, then accepts one connection.
 * Returns -1 with EAGAIN on timeout or another errno on failure. */
int bs3_nbd_accept_timeout(int listen_fd, int timeout_ms) {
    if (listen_fd < 0) {
        return fail_errno(EBADF);
    }
    if (timeout_ms < 0) {
        return fail_errno(EINVAL);
    }
    for (;;) {
        struct pollfd pfd;
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return fail_errno(errno);
        }
        if (pr == 0) {
            return fail_errno(EAGAIN);
        }
        int cfd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            int e = errno;
            if (e == EINTR) {
                continue;
            }
            if (e == EAGAIN || e == EWOULDBLOCK || e == ECONNABORTED) {
                return fail_errno(EAGAIN);
            }
            return fail_errno(e);
        }
        if (enable_tcp_nodelay(cfd) != 0) {
            int e = g_last_errno;
            (void)close(cfd);
            return fail_errno(e);
        }
        g_last_errno = 0;
        return cfd;
    }
}
