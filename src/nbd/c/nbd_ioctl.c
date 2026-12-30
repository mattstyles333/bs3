/* Minimal Linux 6.8+ /dev/nbdX ioctl & AF_UNIX socketpair shim for BS3.
 * Zero external C library dependencies.
 * Compiled strictly with:
 *   -std=c11 -Wall -Wextra -Werror -Wshadow -Wconversion -Wsign-conversion
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fs.h>
#include <linux/nbd.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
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

static int valid_geometry(uint32_t blksize, uint64_t size_bytes) {
    if (blksize < 512u || blksize > 4096u) {
        return 0;
    }
    if ((blksize & (blksize - 1u)) != 0u) {
        return 0;
    }
    if (size_bytes == 0u) {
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

/* Creates an AF_UNIX SOCK_STREAM | SOCK_CLOEXEC socketpair with sized send/recv buffers. */
int bs3_nbd_socketpair(int *out_kernel_fd, int *out_server_fd) {
    if (out_kernel_fd == NULL || out_server_fd == NULL) {
        return fail_errno(EINVAL);
    }
    *out_kernel_fd = -1;
    *out_server_fd = -1;

    int fds[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
        return fail_errno(errno);
    }

    int buf_bytes = BS3_NBD_SOCK_BUF_BYTES;
    (void)setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_bytes, (socklen_t)sizeof(buf_bytes));
    (void)setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &buf_bytes, (socklen_t)sizeof(buf_bytes));
    (void)setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &buf_bytes, (socklen_t)sizeof(buf_bytes));
    (void)setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_bytes, (socklen_t)sizeof(buf_bytes));

    *out_kernel_fd = fds[0];
    *out_server_fd = fds[1];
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

    if (ioctl(dev_fd, NBD_CLEAR_SOCK, 0) < 0) {
        return fail_errno(errno);
    }
    if (ioctl(dev_fd, NBD_SET_BLKSIZE, (unsigned long)blksize) < 0) {
        return fail_errno(errno);
    }
    if (ioctl(dev_fd, NBD_SET_SIZE_BLOCKS, blocks) < 0) {
        return fail_errno(errno);
    }
    if (ioctl(dev_fd, NBD_SET_FLAGS, (unsigned long)nbd_flags) < 0) {
        return fail_errno(errno);
    }
    if (timeout_s > 0u) {
        if (ioctl(dev_fd, NBD_SET_TIMEOUT, (unsigned long)timeout_s) < 0) {
            return fail_errno(errno);
        }
    }
    if ((nbd_flags & (uint32_t)NBD_FLAG_READ_ONLY) != 0u) {
        int ro = 1;
        if (ioctl(dev_fd, BLKROSET, &ro) < 0) {
            return fail_errno(errno);
        }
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
