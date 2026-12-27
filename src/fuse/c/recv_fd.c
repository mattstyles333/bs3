/* The calls Blood cannot make: the socketpair and `SCM_RIGHTS` that `fusermount3` needs, and a `writev` of
   two borrowed slices. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

/* `out` gets two native ints: ours (close-on-exec), then the child's (inherited by exec). */
int bs3_socketpair(uint8_t *out, size_t len) {
    int fds[2];
    if (len < sizeof fds) {
        errno = EINVAL;
        return -1;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0)
        return -1;
    if (fcntl(fds[1], F_SETFD, 0) != 0) {
        int e = errno;
        close(fds[0]);
        close(fds[1]);
        errno = e;
        return -1;
    }
    memcpy(out, fds, sizeof fds);
    return 0;
}

/* The descriptor `fusermount3` sent over `sock`, close-on-exec. Never blocks: it was sent before exit. */
int bs3_recv_fd(int sock) {
    char byte = 0;
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } control;
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.buf;
    msg.msg_controllen = sizeof control.buf;
    ssize_t n;
    do
        n = recvmsg(sock, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    while (n < 0 && errno == EINTR);
    if (n < 0)
        return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (n == 0 || c == NULL || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
        c->cmsg_len != CMSG_LEN(sizeof(int))) {
        errno = EPROTO;
        return -1;
    }
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    return fd;
}

/* A `/dev/fuse` reply must arrive in one write. */
long long bs3_fuse_reply(int fd, const uint8_t *header, size_t header_len, const uint8_t *payload, size_t payload_len) {
    struct iovec iov[2] = {
        {.iov_base = (void *)header, .iov_len = header_len},
        {.iov_base = (void *)payload, .iov_len = payload_len},
    };
    return writev(fd, iov, payload_len ? 2 : 1);
}
