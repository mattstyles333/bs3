/* Raw Linux io_uring + ublk UAPI shim for BS3 Block.
 * Zero external C library dependencies (no liburing); talks directly to
 * syscall(__NR_io_uring_setup/enter/register) and <linux/ublk_cmd.h>.
 * Compatible with Linux >= 6.0 (audited against Linux 6.8 UAPI) and glibc/busybox.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <linux/ublk_cmd.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Compile-time ABI assertions against the system's Linux UAPI headers. */
_Static_assert(sizeof(struct ublksrv_ctrl_cmd) <= 80, "ublksrv_ctrl_cmd exceeds SQE128 cmd slot");
_Static_assert(sizeof(struct ublksrv_ctrl_cmd) == 32, "ublksrv_ctrl_cmd must be 32 bytes");
_Static_assert(sizeof(struct ublksrv_ctrl_dev_info) == 64, "ublksrv_ctrl_dev_info must be 64 bytes");
_Static_assert(sizeof(struct ublksrv_io_cmd) == 16, "ublksrv_io_cmd must be 16 bytes");
_Static_assert(sizeof(struct ublksrv_io_desc) == 24, "ublksrv_io_desc must be 24 bytes");
_Static_assert(sizeof(struct io_uring_sqe) == 64, "io_uring_sqe must be 64 bytes");
_Static_assert(sizeof(struct io_uring_cqe) == 16, "io_uring_cqe must be 16 bytes");
_Static_assert(offsetof(struct io_uring_sqe, cmd) == 48, "io_uring_sqe.cmd offset must be 48");
_Static_assert(offsetof(struct io_uring_sqe, cmd_op) == 8, "io_uring_sqe.cmd_op offset must be 8");
_Static_assert(sizeof(struct ublk_params) == 112, "ublk_params must be 112 bytes");

#ifndef UBLK_F_CMD_IOCTL_ENCODE
#error "Linux UAPI header missing UBLK_F_CMD_IOCTL_ENCODE"
#endif

#ifndef IORING_SETUP_SQE128
#error "Linux UAPI header missing IORING_SETUP_SQE128"
#endif

#ifndef IORING_SETUP_COOP_TASKRUN
#error "Linux UAPI header missing IORING_SETUP_COOP_TASKRUN"
#endif

/* Wire size for serialized io_desc returned by bs3_ublk_queue_wait:
 *   0..1:  tag (u16 LE)
 *   2:     op (u8)
 *   3:     pad (u8 = 0)
 *   4..7:  flags (u32 LE)
 *   8..15: start_sector (u64 LE)
 *   16..19: nr_sectors (u32 LE)
 *   20..23: cqe_res (i32 LE)
 */
#define BS3_UBLK_IO_REQ_WIRE_LEN 24U

#define BS3_UBLK_CTRL_RING_ENTRIES 4U
#define BS3_UBLK_CTRL_DEV_PATH "/dev/ublk-control"
#define BS3_UBLK_MAX_IO_BUF_BYTES (32U * 1024U * 1024U)

struct bs3_uring {
    int ring_fd;
    void *sq_ring;
    size_t sq_ring_sz;
    void *cq_ring;
    size_t cq_ring_sz;
    void *sqes;
    size_t sqes_sz;
    size_t sqe_size;
    size_t cqe_size;
    int single_mmap;

    uint32_t *sq_head;
    uint32_t *sq_tail;
    uint32_t *sq_mask;
    uint32_t *sq_array;

    uint32_t *cq_head;
    uint32_t *cq_tail;
    uint32_t *cq_mask;
    uint8_t *cqes;
};

struct bs3_ublk_ctrl {
    int dev_fd;
    struct bs3_uring ring;
};

struct bs3_ublk_queue {
    int dev_fd;
    int32_t dev_id;
    uint16_t q_id;
    uint16_t queue_depth;
    uint32_t max_io_buf_bytes;
    struct bs3_uring ring;
    struct ublksrv_io_desc *cmd_buf;
    size_t cmd_buf_sz;
    uint8_t *io_bufs;
    size_t io_bufs_sz;
};

static int sys_io_uring_setup(unsigned entries, struct io_uring_params *p) {
    return (int)syscall(__NR_io_uring_setup, entries, p);
}

static int sys_io_uring_enter(int fd, unsigned to_submit, unsigned min_complete,
                              unsigned flags, sigset_t *sig, size_t sigsz) {
    return (int)syscall(__NR_io_uring_enter, fd, to_submit, min_complete, flags, sig, sigsz);
}

static int sys_io_uring_register(int fd, unsigned opcode, const void *arg, unsigned nr_args) {
    return (int)syscall(__NR_io_uring_register, fd, opcode, arg, nr_args);
}

static uint32_t next_pow2_u32(uint32_t n) {
    if (n <= 1U) {
        return 1U;
    }
    n--;
    n |= n >> 1;
    n |= n >> 2;
    n |= n >> 4;
    n |= n >> 8;
    n |= n >> 16;
    return n + 1U;
}

static size_t align_up(size_t n, size_t align) {
    return (n + align - 1U) & ~(align - 1U);
}

static void put_u16_le(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)(v & 0xffU);
    dst[1] = (uint8_t)((v >> 8) & 0xffU);
}

static void put_u32_le(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xffU);
    dst[1] = (uint8_t)((v >> 8) & 0xffU);
    dst[2] = (uint8_t)((v >> 16) & 0xffU);
    dst[3] = (uint8_t)((v >> 24) & 0xffU);
}

static void put_u64_le(uint8_t *dst, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        dst[i] = (uint8_t)((v >> (i * 8)) & 0xffU);
    }
}

static void uring_destroy(struct bs3_uring *r) {
    if (r->sqes != NULL && r->sqes != MAP_FAILED) {
        munmap(r->sqes, r->sqes_sz);
        r->sqes = NULL;
    }
    if (!r->single_mmap && r->cq_ring != NULL && r->cq_ring != MAP_FAILED) {
        munmap(r->cq_ring, r->cq_ring_sz);
        r->cq_ring = NULL;
    }
    if (r->sq_ring != NULL && r->sq_ring != MAP_FAILED) {
        munmap(r->sq_ring, r->sq_ring_sz);
        r->sq_ring = NULL;
    }
    if (r->ring_fd >= 0) {
        close(r->ring_fd);
        r->ring_fd = -1;
    }
}

static int uring_init(struct bs3_uring *r, uint32_t entries, uint32_t setup_flags, int fixed_fd) {
    memset(r, 0, sizeof(*r));
    r->ring_fd = -1;

    struct io_uring_params p;
    memset(&p, 0, sizeof(p));
    p.flags = setup_flags;

    int fd = sys_io_uring_setup(entries, &p);
    if (fd < 0) {
        return -1;
    }
    r->ring_fd = fd;
    r->sqe_size = (setup_flags & IORING_SETUP_SQE128) ? 128U : 64U;
    r->cqe_size = (setup_flags & IORING_SETUP_CQE32) ? 32U : 16U;

    size_t sring_sz = (size_t)p.sq_off.array + (size_t)p.sq_entries * sizeof(uint32_t);
    size_t cring_sz = (size_t)p.cq_off.cqes + (size_t)p.cq_entries * r->cqe_size;
    if (p.features & IORING_FEAT_SINGLE_MMAP) {
        if (cring_sz > sring_sz) {
            sring_sz = cring_sz;
        }
        cring_sz = sring_sz;
        r->single_mmap = 1;
    }

    r->sq_ring_sz = sring_sz;
    r->sq_ring = mmap(NULL, sring_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                      fd, IORING_OFF_SQ_RING);
    if (r->sq_ring == MAP_FAILED) {
        int e = errno;
        r->sq_ring = NULL;
        uring_destroy(r);
        errno = e;
        return -1;
    }

    if (r->single_mmap) {
        r->cq_ring = r->sq_ring;
        r->cq_ring_sz = sring_sz;
    } else {
        r->cq_ring_sz = cring_sz;
        r->cq_ring = mmap(NULL, cring_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                          fd, IORING_OFF_CQ_RING);
        if (r->cq_ring == MAP_FAILED) {
            int e = errno;
            r->cq_ring = NULL;
            uring_destroy(r);
            errno = e;
            return -1;
        }
    }

    r->sqes_sz = (size_t)p.sq_entries * r->sqe_size;
    r->sqes = mmap(NULL, r->sqes_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                   fd, IORING_OFF_SQES);
    if (r->sqes == MAP_FAILED) {
        int e = errno;
        r->sqes = NULL;
        uring_destroy(r);
        errno = e;
        return -1;
    }

    uint8_t *sq_base = (uint8_t *)r->sq_ring;
    r->sq_head = (uint32_t *)(sq_base + p.sq_off.head);
    r->sq_tail = (uint32_t *)(sq_base + p.sq_off.tail);
    r->sq_mask = (uint32_t *)(sq_base + p.sq_off.ring_mask);
    r->sq_array = (uint32_t *)(sq_base + p.sq_off.array);

    uint8_t *cq_base = (uint8_t *)r->cq_ring;
    r->cq_head = (uint32_t *)(cq_base + p.cq_off.head);
    r->cq_tail = (uint32_t *)(cq_base + p.cq_off.tail);
    r->cq_mask = (uint32_t *)(cq_base + p.cq_off.ring_mask);
    r->cqes = cq_base + p.cq_off.cqes;

    if (fixed_fd >= 0) {
        int fds[1] = {fixed_fd};
        if (sys_io_uring_register(fd, IORING_REGISTER_FILES, fds, 1U) < 0) {
            int e = errno;
            uring_destroy(r);
            errno = e;
            return -1;
        }
    }

    return 0;
}

static struct io_uring_sqe *uring_get_sqe(struct bs3_uring *r) {
    uint32_t head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
    uint32_t tail = *r->sq_tail;
    uint32_t mask = *r->sq_mask;
    if ((tail - head) > mask) {
        errno = EBUSY;
        return NULL;
    }
    uint32_t idx = tail & mask;
    uint8_t *ptr = (uint8_t *)r->sqes + (size_t)idx * r->sqe_size;
    memset(ptr, 0, r->sqe_size);
    return (struct io_uring_sqe *)ptr;
}

static void uring_push_sqe(struct bs3_uring *r, struct io_uring_sqe *sqe) {
    ptrdiff_t off = (uint8_t *)sqe - (uint8_t *)r->sqes;
    uint32_t idx = (uint32_t)((size_t)off / r->sqe_size);
    uint32_t tail = *r->sq_tail;
    uint32_t mask = *r->sq_mask;
    r->sq_array[tail & mask] = idx;
    __atomic_store_n(r->sq_tail, tail + 1U, __ATOMIC_RELEASE);
}

static int uring_enter_retry(int ring_fd, unsigned to_submit, unsigned min_complete, unsigned flags) {
    int ret;
    do {
        ret = sys_io_uring_enter(ring_fd, to_submit, min_complete, flags, NULL, 0);
        if (ret >= 0) {
            return ret;
        }
        /* Once submitted, do not re-submit on EINTR; only wait for completions. */
        if (to_submit > 0U && min_complete > 0U) {
            to_submit = 0U;
        }
    } while (errno == EINTR && min_complete > 0U);
    return -1;
}

static int uring_wait_cqe(struct bs3_uring *r, struct io_uring_cqe *out) {
    for (;;) {
        uint32_t head = *r->cq_head;
        uint32_t tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
        if (head != tail) {
            uint32_t mask = *r->cq_mask;
            uint8_t *ptr = r->cqes + (size_t)(head & mask) * r->cqe_size;
            memcpy(out, ptr, sizeof(*out));
            __atomic_store_n(r->cq_head, head + 1U, __ATOMIC_RELEASE);
            return 0;
        }
        if (uring_enter_retry(r->ring_fd, 0U, 1U, IORING_ENTER_GETEVENTS) < 0) {
            return -1;
        }
    }
}

static int ctrl_issue_cmd(struct bs3_ublk_ctrl *ctrl, uint32_t cmd_op,
                          const struct ublksrv_ctrl_cmd *cmd) {
    struct io_uring_sqe *sqe = uring_get_sqe(&ctrl->ring);
    if (sqe == NULL) {
        return -1;
    }
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->flags = IOSQE_FIXED_FILE;
    sqe->fd = 0;
    sqe->cmd_op = cmd_op;
    sqe->user_data = (uint64_t)cmd_op;
    memcpy(sqe->cmd, cmd, sizeof(*cmd));
    uring_push_sqe(&ctrl->ring, sqe);

    if (uring_enter_retry(ctrl->ring.ring_fd, 1U, 1U, IORING_ENTER_GETEVENTS) < 0) {
        return -1;
    }
    struct io_uring_cqe cqe;
    if (uring_wait_cqe(&ctrl->ring, &cqe) < 0) {
        return -1;
    }
    if (cqe.res < 0) {
        errno = -cqe.res;
        return -1;
    }
    return cqe.res;
}

/* Pure C ABI self-check callable without root or /dev/ublk-control. Returns 0 on match. */
int bs3_ublk_abi_check(void) {
    if (sizeof(struct ublksrv_ctrl_cmd) != 32U) {
        return 1;
    }
    if (sizeof(struct ublksrv_ctrl_dev_info) != 64U) {
        return 2;
    }
    if (sizeof(struct ublksrv_io_cmd) != 16U) {
        return 3;
    }
    if (sizeof(struct ublksrv_io_desc) != 24U) {
        return 4;
    }
    if (sizeof(struct io_uring_sqe) != 64U) {
        return 5;
    }
    if (sizeof(struct io_uring_cqe) != 16U) {
        return 6;
    }
    if (offsetof(struct io_uring_sqe, cmd) != 48U) {
        return 7;
    }
    if (offsetof(struct io_uring_sqe, cmd_op) != 8U) {
        return 8;
    }
    if (sizeof(struct ublk_params) != 112U) {
        return 9;
    }
    if (UBLK_IO_OP_READ != 0 || UBLK_IO_OP_WRITE != 1 || UBLK_IO_OP_FLUSH != 2 ||
        UBLK_IO_OP_DISCARD != 3 || UBLK_IO_OP_WRITE_ZEROES != 5) {
        return 10;
    }
    if (UBLK_IO_F_FUA != (1U << 13)) {
        return 11;
    }
    if (UBLK_ATTR_READ_ONLY != (1 << 0) || UBLK_ATTR_VOLATILE_CACHE != (1 << 2) ||
        UBLK_ATTR_FUA != (1 << 3)) {
        return 12;
    }
    if (UBLK_F_CMD_IOCTL_ENCODE != (1UL << 6)) {
        return 13;
    }
    if (UBLKSRV_CMD_BUF_OFFSET != 0) {
        return 14;
    }
    return 0;
}

/* Per-thread saved errno for pointer-returning open functions (ctrl_open / queue_open). */
static _Thread_local int g_bs3_ublk_saved_errno = 0;

int bs3_ublk_last_errno(void) {
    return g_bs3_ublk_saved_errno;
}

void *bs3_ublk_ctrl_open(void) {
    int fd = open(BS3_UBLK_CTRL_DEV_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        g_bs3_ublk_saved_errno = errno;
        return NULL;
    }
    struct bs3_ublk_ctrl *ctrl = calloc(1, sizeof(*ctrl));
    if (ctrl == NULL) {
        int e = errno;
        close(fd);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    ctrl->dev_fd = fd;
    ctrl->ring.ring_fd = -1;

    if (uring_init(&ctrl->ring, BS3_UBLK_CTRL_RING_ENTRIES, IORING_SETUP_SQE128, fd) < 0) {
        int e = errno;
        close(fd);
        free(ctrl);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    g_bs3_ublk_saved_errno = 0;
    return ctrl;
}

void bs3_ublk_ctrl_close(void *ctrl_ptr) {
    struct bs3_ublk_ctrl *ctrl = (struct bs3_ublk_ctrl *)ctrl_ptr;
    if (ctrl == NULL) {
        return;
    }
    uring_destroy(&ctrl->ring);
    if (ctrl->dev_fd >= 0) {
        close(ctrl->dev_fd);
        ctrl->dev_fd = -1;
    }
    free(ctrl);
}

int bs3_ublk_add_dev(void *ctrl_ptr, int32_t dev_id, uint16_t nr_hw_queues, uint16_t queue_depth,
                     uint32_t max_io_buf_bytes, uint64_t flags, int32_t *out_dev_id) {
    struct bs3_ublk_ctrl *ctrl = (struct bs3_ublk_ctrl *)ctrl_ptr;
    if (ctrl == NULL || out_dev_id == NULL || nr_hw_queues == 0U || nr_hw_queues > UBLK_MAX_NR_QUEUES ||
        queue_depth == 0U || queue_depth > UBLK_MAX_QUEUE_DEPTH ||
        max_io_buf_bytes == 0U || max_io_buf_bytes > BS3_UBLK_MAX_IO_BUF_BYTES) {
        errno = EINVAL;
        return -1;
    }

    struct ublksrv_ctrl_dev_info info;
    memset(&info, 0, sizeof(info));
    info.nr_hw_queues = nr_hw_queues;
    info.queue_depth = queue_depth;
    info.max_io_buf_bytes = max_io_buf_bytes;
    info.dev_id = (uint32_t)dev_id;
    info.ublksrv_pid = getpid();
    info.flags = flags | UBLK_F_CMD_IOCTL_ENCODE;

    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;
    cmd.len = (uint16_t)sizeof(info);
    cmd.addr = (uint64_t)(uintptr_t)&info;

    if (ctrl_issue_cmd(ctrl, UBLK_U_CMD_ADD_DEV, &cmd) < 0) {
        return -1;
    }
    *out_dev_id = (int32_t)info.dev_id;
    return 0;
}

int bs3_ublk_set_params(void *ctrl_ptr, int32_t dev_id, uint64_t dev_sectors,
                        uint32_t logical_bs_shift, uint32_t physical_bs_shift,
                        uint32_t io_opt_shift, uint32_t max_sectors, uint32_t attrs,
                        uint32_t discard_granularity, uint32_t max_discard_sectors,
                        uint32_t max_write_zeroes_sectors) {
    struct bs3_ublk_ctrl *ctrl = (struct bs3_ublk_ctrl *)ctrl_ptr;
    if (ctrl == NULL || dev_id < 0 || logical_bs_shift > 255U || physical_bs_shift > 255U ||
        io_opt_shift > 255U) {
        errno = EINVAL;
        return -1;
    }

    struct ublk_params params;
    memset(&params, 0, sizeof(params));
    params.len = (uint32_t)sizeof(params);
    params.types = UBLK_PARAM_TYPE_BASIC;

    params.basic.attrs = attrs;
    params.basic.logical_bs_shift = (uint8_t)logical_bs_shift;
    params.basic.physical_bs_shift = (uint8_t)physical_bs_shift;
    params.basic.io_opt_shift = (uint8_t)io_opt_shift;
    params.basic.io_min_shift = (uint8_t)logical_bs_shift;
    params.basic.max_sectors = max_sectors;
    params.basic.dev_sectors = dev_sectors;

    if (discard_granularity > 0U || max_discard_sectors > 0U || max_write_zeroes_sectors > 0U) {
        params.types |= UBLK_PARAM_TYPE_DISCARD;
        params.discard.discard_alignment = 0U;
        params.discard.discard_granularity = discard_granularity;
        params.discard.max_discard_sectors = max_discard_sectors;
        params.discard.max_write_zeroes_sectors = max_write_zeroes_sectors;
        params.discard.max_discard_segments = 1U;
    }

    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;
    cmd.len = (uint16_t)sizeof(params);
    cmd.addr = (uint64_t)(uintptr_t)&params;

    return ctrl_issue_cmd(ctrl, UBLK_U_CMD_SET_PARAMS, &cmd) < 0 ? -1 : 0;
}

int bs3_ublk_start_dev(void *ctrl_ptr, int32_t dev_id, int32_t daemon_pid) {
    struct bs3_ublk_ctrl *ctrl = (struct bs3_ublk_ctrl *)ctrl_ptr;
    if (ctrl == NULL || dev_id < 0) {
        errno = EINVAL;
        return -1;
    }
    if (daemon_pid <= 0) {
        daemon_pid = (int32_t)getpid();
    }

    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;
    cmd.data[0] = (uint64_t)(int64_t)daemon_pid;

    return ctrl_issue_cmd(ctrl, UBLK_U_CMD_START_DEV, &cmd) < 0 ? -1 : 0;
}

int bs3_ublk_stop_dev(void *ctrl_ptr, int32_t dev_id) {
    struct bs3_ublk_ctrl *ctrl = (struct bs3_ublk_ctrl *)ctrl_ptr;
    if (ctrl == NULL || dev_id < 0) {
        errno = EINVAL;
        return -1;
    }

    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;

    return ctrl_issue_cmd(ctrl, UBLK_U_CMD_STOP_DEV, &cmd) < 0 ? -1 : 0;
}

int bs3_ublk_del_dev(void *ctrl_ptr, int32_t dev_id) {
    struct bs3_ublk_ctrl *ctrl = (struct bs3_ublk_ctrl *)ctrl_ptr;
    if (ctrl == NULL || dev_id < 0) {
        errno = EINVAL;
        return -1;
    }

    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;

    return ctrl_issue_cmd(ctrl, UBLK_U_CMD_DEL_DEV, &cmd) < 0 ? -1 : 0;
}

static uint8_t *queue_tag_buf(const struct bs3_ublk_queue *q, uint16_t tag) {
    return q->io_bufs + (size_t)tag * (size_t)q->max_io_buf_bytes;
}

static int queue_submit_io_cmd(struct bs3_ublk_queue *q, uint32_t cmd_op, uint16_t tag, int32_t result) {
    struct io_uring_sqe *sqe = uring_get_sqe(&q->ring);
    if (sqe == NULL) {
        return -1;
    }
    struct ublksrv_io_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.q_id = q->q_id;
    cmd.tag = tag;
    cmd.result = result;
    cmd.addr = (uint64_t)(uintptr_t)queue_tag_buf(q, tag);

    sqe->opcode = IORING_OP_URING_CMD;
    sqe->flags = IOSQE_FIXED_FILE;
    sqe->fd = 0;
    sqe->cmd_op = cmd_op;
    sqe->user_data = (uint64_t)tag;
    memcpy(sqe->cmd, &cmd, sizeof(cmd));
    uring_push_sqe(&q->ring, sqe);
    return 0;
}

void bs3_ublk_queue_close(void *q_ptr) {
    struct bs3_ublk_queue *q = (struct bs3_ublk_queue *)q_ptr;
    if (q == NULL) {
        return;
    }
    if (q->cmd_buf != NULL && q->cmd_buf != MAP_FAILED) {
        munmap(q->cmd_buf, q->cmd_buf_sz);
        q->cmd_buf = NULL;
    }
    free(q->io_bufs);
    q->io_bufs = NULL;
    uring_destroy(&q->ring);
    if (q->dev_fd >= 0) {
        close(q->dev_fd);
        q->dev_fd = -1;
    }
    free(q);
}

void *bs3_ublk_queue_open(int32_t dev_id, uint16_t q_id, uint16_t queue_depth, uint32_t max_io_buf_bytes) {
    if (dev_id < 0 || q_id >= UBLK_MAX_NR_QUEUES || queue_depth == 0U ||
        queue_depth > UBLK_MAX_QUEUE_DEPTH || max_io_buf_bytes == 0U ||
        max_io_buf_bytes > BS3_UBLK_MAX_IO_BUF_BYTES) {
        g_bs3_ublk_saved_errno = EINVAL;
        errno = EINVAL;
        return NULL;
    }

    char path[64];
    int plen = snprintf(path, sizeof(path), "/dev/ublkc%d", (int)dev_id);
    if (plen <= 0 || (size_t)plen >= sizeof(path)) {
        g_bs3_ublk_saved_errno = EINVAL;
        errno = EINVAL;
        return NULL;
    }

    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        g_bs3_ublk_saved_errno = errno;
        return NULL;
    }

    struct bs3_ublk_queue *q = calloc(1, sizeof(*q));
    if (q == NULL) {
        int e = errno;
        close(fd);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    q->dev_fd = fd;
    q->dev_id = dev_id;
    q->q_id = q_id;
    q->queue_depth = queue_depth;
    q->max_io_buf_bytes = max_io_buf_bytes;
    q->ring.ring_fd = -1;

    uint32_t ring_entries = next_pow2_u32((uint32_t)queue_depth);
    if (uring_init(&q->ring, ring_entries, IORING_SETUP_COOP_TASKRUN, fd) < 0) {
        int e = errno;
        bs3_ublk_queue_close(q);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }

    long page_sz_raw = sysconf(_SC_PAGESIZE);
    size_t page_sz = (page_sz_raw > 0) ? (size_t)page_sz_raw : 4096U;
    q->cmd_buf_sz = align_up((size_t)queue_depth * sizeof(struct ublksrv_io_desc), page_sz);
    off_t cmd_off = (off_t)UBLKSRV_CMD_BUF_OFFSET +
                    (off_t)q_id * (off_t)(UBLK_MAX_QUEUE_DEPTH * sizeof(struct ublksrv_io_desc));
    void *cmd_map = mmap(NULL, q->cmd_buf_sz, PROT_READ, MAP_SHARED | MAP_POPULATE, fd, cmd_off);
    if (cmd_map == MAP_FAILED) {
        int e = errno;
        bs3_ublk_queue_close(q);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    q->cmd_buf = (struct ublksrv_io_desc *)cmd_map;

    /* Check for overflow before allocating tag buffers. */
    if ((size_t)queue_depth > SIZE_MAX / (size_t)max_io_buf_bytes) {
        bs3_ublk_queue_close(q);
        g_bs3_ublk_saved_errno = ENOMEM;
        errno = ENOMEM;
        return NULL;
    }
    q->io_bufs_sz = (size_t)queue_depth * (size_t)max_io_buf_bytes;
    void *bufs = NULL;
    int aerr = posix_memalign(&bufs, page_sz, q->io_bufs_sz);
    if (aerr != 0 || bufs == NULL) {
        int e = (aerr != 0) ? aerr : ENOMEM;
        bs3_ublk_queue_close(q);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    memset(bufs, 0, q->io_bufs_sz);
    q->io_bufs = (uint8_t *)bufs;

    for (uint16_t tag = 0; tag < queue_depth; tag++) {
        if (queue_submit_io_cmd(q, UBLK_U_IO_FETCH_REQ, tag, 0) < 0) {
            int e = errno;
            bs3_ublk_queue_close(q);
            g_bs3_ublk_saved_errno = e;
            errno = e;
            return NULL;
        }
    }
    if (uring_enter_retry(q->ring.ring_fd, (unsigned)queue_depth, 0U, 0U) < 0) {
        int e = errno;
        bs3_ublk_queue_close(q);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }

    g_bs3_ublk_saved_errno = 0;
    return q;
}

/* Returns:
 *   1 if a request descriptor was written into out_req (24 bytes LE),
 *   0 if the queue received UBLK_IO_RES_ABORT (-ENODEV) during teardown,
 *  -1 on error (errno set).
 */
int bs3_ublk_queue_wait(void *q_ptr, uint8_t *out_req, size_t out_len) {
    struct bs3_ublk_queue *q = (struct bs3_ublk_queue *)q_ptr;
    if (q == NULL || out_req == NULL || out_len < BS3_UBLK_IO_REQ_WIRE_LEN) {
        errno = EINVAL;
        return -1;
    }

    struct io_uring_cqe cqe;
    if (uring_wait_cqe(&q->ring, &cqe) < 0) {
        return -1;
    }
    if (cqe.res == UBLK_IO_RES_ABORT) {
        return 0;
    }
    if (cqe.res < 0) {
        errno = -cqe.res;
        return -1;
    }

    uint16_t tag = (uint16_t)cqe.user_data;
    if (tag >= q->queue_depth) {
        errno = EPROTO;
        return -1;
    }

    const struct ublksrv_io_desc *iod = &q->cmd_buf[tag];
    uint8_t op = ublksrv_get_op(iod);
    uint32_t flags = ublksrv_get_flags(iod);
    uint64_t start_sector = iod->start_sector;
    uint32_t nr_sectors = iod->nr_sectors;

    put_u16_le(out_req + 0, tag);
    out_req[2] = op;
    out_req[3] = 0U;
    put_u32_le(out_req + 4, flags);
    put_u64_le(out_req + 8, start_sector);
    put_u32_le(out_req + 16, nr_sectors);
    put_u32_le(out_req + 20, (uint32_t)cqe.res);
    return 1;
}

int bs3_ublk_queue_read_buf(void *q_ptr, uint16_t tag, uint8_t *dst, size_t len) {
    struct bs3_ublk_queue *q = (struct bs3_ublk_queue *)q_ptr;
    if (q == NULL || tag >= q->queue_depth || len > q->max_io_buf_bytes) {
        errno = EINVAL;
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    if (dst == NULL) {
        errno = EINVAL;
        return -1;
    }
    memcpy(dst, queue_tag_buf(q, tag), len);
    return 0;
}

int bs3_ublk_queue_write_buf(void *q_ptr, uint16_t tag, const uint8_t *src, size_t len) {
    struct bs3_ublk_queue *q = (struct bs3_ublk_queue *)q_ptr;
    if (q == NULL || tag >= q->queue_depth || len > q->max_io_buf_bytes) {
        errno = EINVAL;
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    if (src == NULL) {
        errno = EINVAL;
        return -1;
    }
    memcpy(queue_tag_buf(q, tag), src, len);
    return 0;
}

int bs3_ublk_queue_commit(void *q_ptr, uint16_t tag, int32_t result) {
    struct bs3_ublk_queue *q = (struct bs3_ublk_queue *)q_ptr;
    if (q == NULL || tag >= q->queue_depth) {
        errno = EINVAL;
        return -1;
    }
    if (queue_submit_io_cmd(q, UBLK_U_IO_COMMIT_AND_FETCH_REQ, tag, result) < 0) {
        return -1;
    }
    if (uring_enter_retry(q->ring.ring_fd, 1U, 0U, 0U) < 0) {
        return -1;
    }
    return 0;
}
