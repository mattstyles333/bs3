/* Minimal POSIX AF_UNIX stream socket shim for the BS3 CSI h2c gRPC server.
   Zero external C library dependencies. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <unistd.h>

/* Creates, binds, chmods, and listens on an AF_UNIX stream socket at `path`.
   If `path` already exists, it is unlinked ONLY when it is a socket (S_ISSOCK);
   regular files, directories, and symlinks fail with EEXIST. */
int bs3_csi_unix_listen(const uint8_t *path_bytes, size_t len, int mode) {
    if (path_bytes == NULL || len == 0) {
        errno = EINVAL;
        return -1;
    }
    if (memchr(path_bytes, '\0', len) != NULL) {
        errno = EINVAL;
        return -1;
    }
    struct sockaddr_un addr;
    if (len >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    char path[sizeof(addr.sun_path)];
    memcpy(path, path_bytes, len);
    path[len] = '\0';

    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            errno = EEXIST;
            return -1;
        }
        if (unlink(path) != 0) {
            return -1;
        }
    } else if (errno != ENOENT) {
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, len + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }

    int safe_mode = mode & 0777;
    if (safe_mode == 0) {
        safe_mode = 0600;
    }
    if (chmod(path, (mode_t)safe_mode) != 0) {
        int e = errno;
        close(fd);
        unlink(path);
        errno = e;
        return -1;
    }

    if (listen(fd, 128) != 0) {
        int e = errno;
        close(fd);
        unlink(path);
        errno = e;
        return -1;
    }

    return fd;
}

/* Accepts one connection on the non-blocking `listen_fd`, waiting with poll when idle,
   retrying on EINTR. Returns >= 0 fd or -1. */
int bs3_csi_unix_accept(int listen_fd) {
    for (;;) {
        int conn = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (conn >= 0) {
            return conn;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd pfd;
            pfd.fd = listen_fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int rc = poll(&pfd, 1, -1);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -1;
            }
            continue;
        }
        return -1;
    }
}

/* Polls the non-blocking `listen_fd` for up to `timeout_ms` and accepts one connection.
   Returns >= 0 fd, or -1 with errno EAGAIN on timeout, EINTR on signal, or
   the accept error. */
int bs3_csi_unix_accept_timeout(int listen_fd, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = listen_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int rc = poll(&pfd, 1, timeout_ms);
    if (rc < 0) {
        return -1;
    }
    if (rc == 0) {
        errno = EAGAIN;
        return -1;
    }
    if (!(pfd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
        errno = EAGAIN;
        return -1;
    }
    return accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
}

/* Unlinks `path` only if it exists and is a socket. */
int bs3_csi_unix_unlink(const uint8_t *path_bytes, size_t len) {
    if (path_bytes == NULL || len == 0) {
        errno = EINVAL;
        return -1;
    }
    if (memchr(path_bytes, '\0', len) != NULL) {
        errno = EINVAL;
        return -1;
    }
    struct sockaddr_un addr;
    if (len >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    char path[sizeof(addr.sun_path)];
    memcpy(path, path_bytes, len);
    path[len] = '\0';
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT ? 0 : -1;
    }
    if (!S_ISSOCK(st.st_mode)) {
        errno = EEXIST;
        return -1;
    }
    return unlink(path);
}

/* Reads up to `len` bytes from `fd`, retrying on EINTR. Returns 0 on EOF, -1 on error. */
long long bs3_csi_recv_some(int fd, uint8_t *buf, size_t len) {
    if (len == 0) {
        return 0;
    }
    if (buf == NULL) {
        errno = EINVAL;
        return -1;
    }
    ssize_t n;
    do {
        n = recv(fd, buf, len, 0);
    } while (n < 0 && errno == EINTR);
    return (long long)n;
}

/* Writes all `len` bytes to `fd` with MSG_NOSIGNAL, retrying on EINTR. Returns 0 or -1. */
int bs3_csi_send_all(int fd, const uint8_t *buf, size_t len) {
    if (buf == NULL && len > 0) {
        errno = EINVAL;
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

/* Closes `fd`. */
int bs3_csi_close(int fd) {
    return close(fd);
}

static uint64_t sat_mul_u64(uint64_t a, uint64_t b) {
    if (a == 0 || b == 0) {
        return 0;
    }
    if (a > UINT64_MAX / b) {
        return UINT64_MAX;
    }
    return a * b;
}

/* Reads POSIX `statvfs(3)` byte and inode totals/availability for `path`.
   Returns 0 on success or `-errno` on failure. */
int bs3_csi_statvfs(
    const char *path,
    uint64_t *out_bytes_total,
    uint64_t *out_bytes_avail,
    uint64_t *out_inodes_total,
    uint64_t *out_inodes_avail
) {
    if (path == NULL || out_bytes_total == NULL || out_bytes_avail == NULL
        || out_inodes_total == NULL || out_inodes_avail == NULL) {
        errno = EINVAL;
        return -EINVAL;
    }
    struct statvfs st;
    if (statvfs(path, &st) != 0) {
        int e = errno;
        if (e <= 0) {
            e = EIO;
        }
        errno = e;
        return -e;
    }
    uint64_t frsize = (uint64_t)st.f_frsize;
    if (frsize == 0) {
        frsize = (uint64_t)st.f_bsize;
    }
    *out_bytes_total = sat_mul_u64((uint64_t)st.f_blocks, frsize);
    *out_bytes_avail = sat_mul_u64((uint64_t)st.f_bavail, frsize);
    *out_inodes_total = (uint64_t)st.f_files;
    *out_inodes_avail = (uint64_t)st.f_favail;
    errno = 0;
    return 0;
}

static void put_u64_le(uint8_t *dst, uint64_t v) {
    for (size_t i = 0; i < 8; i++) {
        dst[i] = (uint8_t)((v >> (unsigned)(i * 8)) & 0xffu);
    }
}

/* Buffer wrapper around `bs3_csi_statvfs` for Blood FFI:
   writes four little-endian u64s into `out[0..32]`
   (`bytes_total`, `bytes_avail`, `inodes_total`, `inodes_avail`).
   Returns 0 on success or `-errno` on failure. */
int bs3_csi_statvfs_buf(
    const uint8_t *path_bytes,
    size_t len,
    uint8_t *out,
    size_t out_len
) {
    if (path_bytes == NULL || len == 0 || out == NULL || out_len < 32) {
        errno = EINVAL;
        return -EINVAL;
    }
    if (memchr(path_bytes, '\0', len) != NULL) {
        errno = EINVAL;
        return -EINVAL;
    }
    if (len >= 4096) {
        errno = ENAMETOOLONG;
        return -ENAMETOOLONG;
    }
    char path[4096];
    memcpy(path, path_bytes, len);
    path[len] = '\0';
    uint64_t bt = 0;
    uint64_t ba = 0;
    uint64_t it = 0;
    uint64_t ia = 0;
    int rc = bs3_csi_statvfs(path, &bt, &ba, &it, &ia);
    if (rc != 0) {
        return rc;
    }
    put_u64_le(out, bt);
    put_u64_le(out + 8, ba);
    put_u64_le(out + 16, it);
    put_u64_le(out + 24, ia);
    return 0;
}
