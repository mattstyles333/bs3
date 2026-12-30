/* Raw Linux io_uring + ublk UAPI shim for BS3 Block.
 * Zero external C library dependencies (no liburing); talks directly to
 * syscall(__NR_io_uring_setup/enter/register) and <linux/ublk_cmd.h>.
 * Compatible with Linux 6.8+ (requires UBLK_F_CMD_IOCTL_ENCODE and 112-byte
 * struct ublk_params) and glibc/busybox.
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

/* Online capacity growth (`UBLK_U_CMD_UPDATE_SIZE`) was added in Linux 6.16.
 * Fallback definitions keep the shim building on 6.8 headers; older kernels
 * reject the encoded command with -EINVAL/-EOPNOTSUPP. */
#ifndef UBLK_CMD_UPDATE_SIZE
#define UBLK_CMD_UPDATE_SIZE 0x15
#endif
#ifndef UBLK_U_CMD_UPDATE_SIZE
#define UBLK_U_CMD_UPDATE_SIZE _IOWR('u', UBLK_CMD_UPDATE_SIZE, struct ublksrv_ctrl_cmd)
#endif

/* Wire size for serialized io_desc returned by bs3_ublk_queue_wait:
 *   0..1:   tag (u16 LE)
 *   2:      op (u8)
 *   3:      pad (u8 = 0)
 *   4..7:   flags (u32 LE)
 *   8..15:  start_sector (u64 LE)
 *   16..19: nr_sectors (u32 LE)
 *   20..23: cqe_res (i32 LE)
 */
#define BS3_UBLK_IO_REQ_WIRE_LEN 24U

#define BS3_UBLK_CTRL_RING_ENTRIES 4U
#define BS3_UBLK_CTRL_DEV_PATH "/dev/ublk-control"

#define BS3_UBLK_MAX_NR_QUEUES 128U
#define BS3_UBLK_MAX_QUEUE_DEPTH 4096U
#define BS3_UBLK_MIN_IO_BUF_BYTES 4096U
#define BS3_UBLK_MAX_IO_BUF_BYTES (16U * 1024U * 1024U)

/* Only ioctl-encoded commands over mmap cmd_buf + page-aligned tag buffers are implemented. */
#define BS3_UBLK_ALLOWED_FLAGS ((uint64_t)UBLK_F_CMD_IOCTL_ENCODE)
#define BS3_UBLK_UNSUPPORTED_KERNEL_FLAGS \
    ((uint64_t)UBLK_F_USER_COPY | (uint64_t)UBLK_F_NEED_GET_DATA | (uint64_t)UBLK_F_SUPPORT_ZERO_COPY)

/* Per-thread saved errno for pointer-returning open/add functions. */
static _Thread_local int g_bs3_ublk_saved_errno = 0;

int bs3_ublk_last_errno(void) {
    return g_bs3_ublk_saved_errno;
}

struct bs3_uring {
    int ring_fd;
    int poisoned;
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
    /* Heap-owned scratch buffers live as long as ctrl so an abandoned/poisoned
     * SQE can never point into reclaimed stack memory. */
    struct ublksrv_ctrl_dev_info scratch_info;
    struct ublk_params scratch_params;
};

struct bs3_ublk_dev {
    int ch_fd;
    int32_t dev_id;
    uint16_t nr_hw_queues;
    uint16_t queue_depth;
    uint32_t max_io_buf_bytes;
    uint64_t flags;
    size_t page_sz;
    size_t tag_stride;
    uint32_t active_queues;
    uint64_t opened_mask[2]; /* Covers q_id 0..127 (BS3_UBLK_MAX_NR_QUEUES). */
};

struct bs3_ublk_queue {
    struct bs3_ublk_dev *dev;
    int32_t dev_id;
    uint16_t q_id;
    uint16_t queue_depth;
    uint32_t max_io_buf_bytes;
    size_t tag_stride;
    pid_t owner_tid;
    uint32_t in_flight_fetches;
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

static pid_t current_tid(void) {
    return (pid_t)syscall(__NR_gettid);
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

static size_t system_page_size(void) {
    long raw = sysconf(_SC_PAGESIZE);
    return (raw > 0) ? (size_t)raw : 4096U;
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
    }
    if (!r->single_mmap && r->cq_ring != NULL && r->cq_ring != MAP_FAILED) {
        munmap(r->cq_ring, r->cq_ring_sz);
    }
    if (r->sq_ring != NULL && r->sq_ring != MAP_FAILED) {
        munmap(r->sq_ring, r->sq_ring_sz);
    }
    if (r->ring_fd >= 0) {
        close(r->ring_fd);
    }
    r->ring_fd = -1;
    r->sq_ring = NULL;
    r->sq_ring_sz = 0U;
    r->cq_ring = NULL;
    r->cq_ring_sz = 0U;
    r->sqes = NULL;
    r->sqes_sz = 0U;
    r->single_mmap = 0;
    r->sq_head = NULL;
    r->sq_tail = NULL;
    r->sq_mask = NULL;
    r->sq_array = NULL;
    r->cq_head = NULL;
    r->cq_tail = NULL;
    r->cq_mask = NULL;
    r->cqes = NULL;
    r->poisoned = 1;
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
    if (r->poisoned || r->ring_fd < 0) {
        errno = EIO;
        return NULL;
    }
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

/* Submits all pending SQEs (tracked via sq_head vs sq_tail) and optionally waits
 * for min_complete CQEs. Retries on EINTR without double-submitting consumed SQEs.
 * Poisons the ring if unconsumed SQEs cannot be flushed on fatal error/EAGAIN. */
static int ring_submit_all(struct bs3_uring *r, uint32_t to_submit, uint32_t min_complete, uint32_t flags) {
    if (r->poisoned || r->ring_fd < 0) {
        errno = EIO;
        return -1;
    }

    uint32_t sq_tail_target = *r->sq_tail;
    uint32_t remaining = to_submit;

    for (;;) {
        uint32_t enter_flags = flags;
        if (min_complete > 0U) {
            enter_flags |= IORING_ENTER_GETEVENTS;
        }
        int ret = sys_io_uring_enter(r->ring_fd, remaining, min_complete, enter_flags, NULL, 0);
        uint32_t now_head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
        uint32_t unconsumed = sq_tail_target - now_head;

        if (ret < 0) {
            int e = errno;
            if (e == EINTR) {
                remaining = unconsumed;
                if (remaining == 0U && min_complete > 0U &&
                    __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE) != *r->cq_head) {
                    return 0;
                }
                continue;
            }
            if (unconsumed > 0U) {
                r->poisoned = 1;
            }
            errno = e;
            return -1;
        }

        if (unconsumed == 0U) {
            if (min_complete == 0U ||
                __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE) != *r->cq_head) {
                return 0;
            }
            remaining = 0U;
            continue;
        }

        if (ret == 0) {
            /* Kernel made no progress consuming SQEs; poison to avoid stale ring reuse. */
            r->poisoned = 1;
            errno = EIO;
            return -1;
        }

        remaining = unconsumed;
    }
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
        if (ring_submit_all(r, 0U, 1U, IORING_ENTER_GETEVENTS) < 0) {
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

    if (ring_submit_all(&ctrl->ring, 1U, 1U, IORING_ENTER_GETEVENTS) < 0) {
        ctrl->ring.poisoned = 1;
        return -1;
    }
    struct io_uring_cqe cqe;
    if (uring_wait_cqe(&ctrl->ring, &cqe) < 0) {
        ctrl->ring.poisoned = 1;
        return -1;
    }
    if (cqe.res < 0) {
        errno = -cqe.res;
        return -1;
    }
    return cqe.res;
}

/* Validates device geometry and feature flags before issuing UBLK_U_CMD_ADD_DEV.
 * Returns 0 if valid, -1 with errno=EINVAL otherwise. */
int bs3_ublk_validate_dev_args(uint16_t nr_hw_queues, uint16_t queue_depth,
                               uint32_t max_io_buf_bytes, uint64_t flags) {
    if (nr_hw_queues == 0U || nr_hw_queues > BS3_UBLK_MAX_NR_QUEUES) {
        errno = EINVAL;
        return -1;
    }
    if (queue_depth == 0U || queue_depth > BS3_UBLK_MAX_QUEUE_DEPTH) {
        errno = EINVAL;
        return -1;
    }
    size_t page_sz = system_page_size();
    if (max_io_buf_bytes < BS3_UBLK_MIN_IO_BUF_BYTES ||
        max_io_buf_bytes > BS3_UBLK_MAX_IO_BUF_BYTES ||
        ((size_t)max_io_buf_bytes % page_sz) != 0U) {
        errno = EINVAL;
        return -1;
    }
    if ((flags & ~BS3_UBLK_ALLOWED_FLAGS) != 0ULL) {
        errno = EINVAL;
        return -1;
    }
    return 0;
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

static void ctrl_best_effort_del(struct bs3_ublk_ctrl *ctrl, int32_t dev_id) {
    if (ctrl->ring.poisoned || dev_id < 0) {
        return;
    }
    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;
    (void)ctrl_issue_cmd(ctrl, UBLK_U_CMD_DEL_DEV, &cmd);
}

/* Creates a ublk device, validates kernel-negotiated geometry and flags, and opens
 * the shared /dev/ublkc<dev_id> descriptor once inside the returned bs3_ublk_dev. */
void *bs3_ublk_add_dev(void *ctrl_ptr, int32_t dev_id, uint16_t nr_hw_queues, uint16_t queue_depth,
                       uint32_t max_io_buf_bytes, uint64_t flags) {
    struct bs3_ublk_ctrl *ctrl = (struct bs3_ublk_ctrl *)ctrl_ptr;
    if (ctrl == NULL) {
        g_bs3_ublk_saved_errno = EINVAL;
        errno = EINVAL;
        return NULL;
    }
    if (bs3_ublk_validate_dev_args(nr_hw_queues, queue_depth, max_io_buf_bytes, flags) < 0) {
        g_bs3_ublk_saved_errno = errno;
        return NULL;
    }

    struct ublksrv_ctrl_dev_info *info = &ctrl->scratch_info;
    memset(info, 0, sizeof(*info));
    info->nr_hw_queues = nr_hw_queues;
    info->queue_depth = queue_depth;
    info->max_io_buf_bytes = max_io_buf_bytes;
    info->dev_id = (uint32_t)dev_id;
    info->ublksrv_pid = getpid();
    info->flags = flags | (uint64_t)UBLK_F_CMD_IOCTL_ENCODE;

    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;
    cmd.len = (uint16_t)sizeof(*info);
    cmd.addr = (uint64_t)(uintptr_t)info;

    if (ctrl_issue_cmd(ctrl, UBLK_U_CMD_ADD_DEV, &cmd) < 0) {
        g_bs3_ublk_saved_errno = errno;
        return NULL;
    }

    int32_t neg_dev_id = (int32_t)info->dev_id;
    if (neg_dev_id < 0 ||
        (info->flags & BS3_UBLK_UNSUPPORTED_KERNEL_FLAGS) != 0ULL ||
        info->nr_hw_queues == 0U || info->nr_hw_queues > BS3_UBLK_MAX_NR_QUEUES ||
        info->queue_depth == 0U || info->queue_depth > BS3_UBLK_MAX_QUEUE_DEPTH ||
        info->max_io_buf_bytes == 0U || info->max_io_buf_bytes > BS3_UBLK_MAX_IO_BUF_BYTES) {
        ctrl_best_effort_del(ctrl, neg_dev_id);
        g_bs3_ublk_saved_errno = EPROTO;
        errno = EPROTO;
        return NULL;
    }

    size_t page_sz = system_page_size();
    size_t tag_stride = align_up((size_t)info->max_io_buf_bytes, page_sz);
    if ((size_t)info->queue_depth > SIZE_MAX / tag_stride) {
        ctrl_best_effort_del(ctrl, neg_dev_id);
        g_bs3_ublk_saved_errno = ENOMEM;
        errno = ENOMEM;
        return NULL;
    }

    char path[64];
    int plen = snprintf(path, sizeof(path), "/dev/ublkc%d", (int)neg_dev_id);
    if (plen <= 0 || (size_t)plen >= sizeof(path)) {
        ctrl_best_effort_del(ctrl, neg_dev_id);
        g_bs3_ublk_saved_errno = EINVAL;
        errno = EINVAL;
        return NULL;
    }

    int ch_fd = open(path, O_RDWR | O_CLOEXEC);
    if (ch_fd < 0) {
        int e = errno;
        ctrl_best_effort_del(ctrl, neg_dev_id);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }

    struct bs3_ublk_dev *dev = calloc(1, sizeof(*dev));
    if (dev == NULL) {
        int e = errno;
        close(ch_fd);
        ctrl_best_effort_del(ctrl, neg_dev_id);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    dev->ch_fd = ch_fd;
    dev->dev_id = neg_dev_id;
    dev->nr_hw_queues = info->nr_hw_queues;
    dev->queue_depth = info->queue_depth;
    dev->max_io_buf_bytes = info->max_io_buf_bytes;
    dev->flags = info->flags;
    dev->page_sz = page_sz;
    dev->tag_stride = tag_stride;

    g_bs3_ublk_saved_errno = 0;
    return dev;
}

int32_t bs3_ublk_dev_id(const void *dev_ptr) {
    const struct bs3_ublk_dev *dev = (const struct bs3_ublk_dev *)dev_ptr;
    return dev ? dev->dev_id : -1;
}

uint16_t bs3_ublk_dev_nr_hw_queues(const void *dev_ptr) {
    const struct bs3_ublk_dev *dev = (const struct bs3_ublk_dev *)dev_ptr;
    return dev ? dev->nr_hw_queues : 0U;
}

uint16_t bs3_ublk_dev_queue_depth(const void *dev_ptr) {
    const struct bs3_ublk_dev *dev = (const struct bs3_ublk_dev *)dev_ptr;
    return dev ? dev->queue_depth : 0U;
}

uint32_t bs3_ublk_dev_max_io_buf_bytes(const void *dev_ptr) {
    const struct bs3_ublk_dev *dev = (const struct bs3_ublk_dev *)dev_ptr;
    return dev ? dev->max_io_buf_bytes : 0U;
}

int bs3_ublk_dev_close(void *dev_ptr) {
    struct bs3_ublk_dev *dev = (struct bs3_ublk_dev *)dev_ptr;
    if (dev == NULL) {
        return 0;
    }
    if (__atomic_load_n(&dev->active_queues, __ATOMIC_ACQUIRE) != 0U) {
        errno = EBUSY;
        return -1;
    }
    if (dev->ch_fd >= 0) {
        close(dev->ch_fd);
        dev->ch_fd = -1;
    }
    free(dev);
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

    struct ublk_params *params = &ctrl->scratch_params;
    memset(params, 0, sizeof(*params));
    params->len = (uint32_t)sizeof(*params);
    params->types = UBLK_PARAM_TYPE_BASIC;

    params->basic.attrs = attrs;
    params->basic.logical_bs_shift = (uint8_t)logical_bs_shift;
    params->basic.physical_bs_shift = (uint8_t)physical_bs_shift;
    params->basic.io_opt_shift = (uint8_t)io_opt_shift;
    params->basic.io_min_shift = (uint8_t)logical_bs_shift;
    params->basic.max_sectors = max_sectors;
    params->basic.dev_sectors = dev_sectors;

    if (discard_granularity > 0U || max_discard_sectors > 0U || max_write_zeroes_sectors > 0U) {
        params->types |= UBLK_PARAM_TYPE_DISCARD;
        params->discard.discard_alignment = 0U;
        params->discard.discard_granularity = discard_granularity;
        params->discard.max_discard_sectors = max_discard_sectors;
        params->discard.max_write_zeroes_sectors = max_write_zeroes_sectors;
        params->discard.max_discard_segments = 1U;
    }

    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;
    cmd.len = (uint16_t)sizeof(*params);
    cmd.addr = (uint64_t)(uintptr_t)params;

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
    cmd.data[0] = (__u64)(uint32_t)daemon_pid;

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

/* Grows a live ublk device to `new_sectors` 512-byte sectors via
 * UBLK_U_CMD_UPDATE_SIZE. Returns 0 on success, or -errno on failure (preserving
 * the kernel's errno, e.g. -EINVAL/-EOPNOTSUPP on kernels without the command). */
int bs3_ublk_ctrl_update_size(void *ctrl_ptr, int32_t dev_id, uint64_t new_sectors) {
    struct bs3_ublk_ctrl *ctrl = (struct bs3_ublk_ctrl *)ctrl_ptr;
    if (ctrl == NULL || dev_id < 0 || new_sectors == 0U) {
        return -EINVAL;
    }

    struct ublksrv_ctrl_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dev_id = (uint32_t)dev_id;
    cmd.queue_id = (uint16_t)-1;
    cmd.data[0] = new_sectors;

    if (ctrl_issue_cmd(ctrl, UBLK_U_CMD_UPDATE_SIZE, &cmd) < 0) {
        int e = errno;
        return (e > 0) ? -e : -EIO;
    }
    return 0;
}

static uint8_t *queue_tag_buf(const struct bs3_ublk_queue *q, uint16_t tag) {
    return q->io_bufs + (size_t)tag * q->tag_stride;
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

/* Strictly non-blocking drain of already-completed CQEs in the CQ ring.
 * Never calls io_uring_enter(), so it cannot hang on driver-owned ublk fetches. */
static void queue_drain_ready_cqes(struct bs3_ublk_queue *q) {
    if (q->ring.ring_fd < 0 || q->ring.cq_ring == NULL ||
        q->ring.cq_head == NULL || q->ring.cq_tail == NULL || q->ring.cq_mask == NULL) {
        return;
    }
    for (;;) {
        uint32_t head = *q->ring.cq_head;
        uint32_t tail = __atomic_load_n(q->ring.cq_tail, __ATOMIC_ACQUIRE);
        if (head == tail) {
            break;
        }
        __atomic_store_n(q->ring.cq_head, head + 1U, __ATOMIC_RELEASE);
        if (q->in_flight_fetches > 0U) {
            q->in_flight_fetches--;
        }
    }
}

static void dev_release_queue_slot(struct bs3_ublk_dev *dev, uint16_t q_id) {
    uint64_t bit = 1ULL << (q_id % 64U);
    __atomic_fetch_and(&dev->opened_mask[q_id / 64U], ~bit, __ATOMIC_RELEASE);
    __atomic_fetch_sub(&dev->active_queues, 1U, __ATOMIC_RELEASE);
}

/* Strict zero-leak queue close.
 * Returns -1 with errno=EPERM on wrong thread (leaving q untouched).
 * Returns -1 with errno=EBUSY if in_flight_fetches > 0 after non-blocking drain
 * (leaving q intact so caller can run STOP_DEV + drain wait() and retry, or call abandon). */
int bs3_ublk_queue_close(void *q_ptr) {
    struct bs3_ublk_queue *q = (struct bs3_ublk_queue *)q_ptr;
    if (q == NULL) {
        return 0;
    }
    if (q->owner_tid != current_tid()) {
        errno = EPERM;
        return -1;
    }

    queue_drain_ready_cqes(q);
    if (q->in_flight_fetches > 0U) {
        errno = EBUSY;
        return -1;
    }

    uring_destroy(&q->ring);
    if (q->cmd_buf != NULL && q->cmd_buf != MAP_FAILED) {
        munmap(q->cmd_buf, q->cmd_buf_sz);
        q->cmd_buf = NULL;
    }
    free(q->io_bufs);
    q->io_bufs = NULL;
    dev_release_queue_slot(q->dev, q->q_id);
    free(q);
    return 0;
}

/* Emergency/unwind queue teardown (pre-START_DEV or poisoned ring).
 * Always tears down io_uring, releases dev->opened_mask/active_queues, and frees q.
 * Frees io_bufs / unmaps cmd_buf ONLY when in_flight_fetches == 0 to avoid kernel UAF. */
int bs3_ublk_queue_abandon(void *q_ptr) {
    struct bs3_ublk_queue *q = (struct bs3_ublk_queue *)q_ptr;
    if (q == NULL) {
        return 0;
    }
    if (q->owner_tid != current_tid()) {
        errno = EPERM;
        return -1;
    }

    queue_drain_ready_cqes(q);
    uring_destroy(&q->ring);

    if (q->in_flight_fetches == 0U) {
        if (q->cmd_buf != NULL && q->cmd_buf != MAP_FAILED) {
            munmap(q->cmd_buf, q->cmd_buf_sz);
            q->cmd_buf = NULL;
        }
        free(q->io_bufs);
        q->io_bufs = NULL;
    }
    dev_release_queue_slot(q->dev, q->q_id);
    free(q);
    return 0;
}

void *bs3_ublk_queue_open(void *dev_ptr, uint16_t q_id) {
    struct bs3_ublk_dev *dev = (struct bs3_ublk_dev *)dev_ptr;
    if (dev == NULL || q_id >= dev->nr_hw_queues || dev->ch_fd < 0) {
        g_bs3_ublk_saved_errno = EINVAL;
        errno = EINVAL;
        return NULL;
    }

    uint64_t bit = 1ULL << (q_id % 64U);
    uint64_t prev = __atomic_fetch_or(&dev->opened_mask[q_id / 64U], bit, __ATOMIC_ACQ_REL);
    if ((prev & bit) != 0ULL) {
        g_bs3_ublk_saved_errno = EBUSY;
        errno = EBUSY;
        return NULL;
    }
    __atomic_fetch_add(&dev->active_queues, 1U, __ATOMIC_ACQ_REL);

    struct bs3_ublk_queue *q = calloc(1, sizeof(*q));
    if (q == NULL) {
        int e = errno;
        dev_release_queue_slot(dev, q_id);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    q->dev = dev;
    q->dev_id = dev->dev_id;
    q->q_id = q_id;
    q->queue_depth = dev->queue_depth;
    q->max_io_buf_bytes = dev->max_io_buf_bytes;
    q->tag_stride = dev->tag_stride;
    q->owner_tid = current_tid();
    q->ring.ring_fd = -1;

    uint32_t ring_entries = next_pow2_u32((uint32_t)q->queue_depth);
    if (uring_init(&q->ring, ring_entries, IORING_SETUP_COOP_TASKRUN, dev->ch_fd) < 0) {
        int e = errno;
        (void)bs3_ublk_queue_abandon(q);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }

    q->cmd_buf_sz = align_up((size_t)q->queue_depth * sizeof(struct ublksrv_io_desc), dev->page_sz);
    off_t cmd_off = (off_t)UBLKSRV_CMD_BUF_OFFSET +
                    (off_t)q_id * (off_t)(UBLK_MAX_QUEUE_DEPTH * sizeof(struct ublksrv_io_desc));
    void *cmd_map = mmap(NULL, q->cmd_buf_sz, PROT_READ, MAP_SHARED | MAP_POPULATE, dev->ch_fd, cmd_off);
    if (cmd_map == MAP_FAILED) {
        int e = errno;
        (void)bs3_ublk_queue_abandon(q);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    q->cmd_buf = (struct ublksrv_io_desc *)cmd_map;

    if ((size_t)q->queue_depth > SIZE_MAX / q->tag_stride) {
        (void)bs3_ublk_queue_abandon(q);
        g_bs3_ublk_saved_errno = ENOMEM;
        errno = ENOMEM;
        return NULL;
    }
    q->io_bufs_sz = (size_t)q->queue_depth * q->tag_stride;
    void *bufs = NULL;
    int aerr = posix_memalign(&bufs, dev->page_sz, q->io_bufs_sz);
    if (aerr != 0 || bufs == NULL) {
        int e = (aerr != 0) ? aerr : ENOMEM;
        (void)bs3_ublk_queue_abandon(q);
        g_bs3_ublk_saved_errno = e;
        errno = e;
        return NULL;
    }
    memset(bufs, 0, q->io_bufs_sz);
    q->io_bufs = (uint8_t *)bufs;

    for (uint16_t tag = 0; tag < q->queue_depth; tag++) {
        if (queue_submit_io_cmd(q, UBLK_U_IO_FETCH_REQ, tag, 0) < 0) {
            int e = errno;
            q->ring.poisoned = 1;
            q->in_flight_fetches = 0U;
            (void)bs3_ublk_queue_abandon(q);
            g_bs3_ublk_saved_errno = e;
            errno = e;
            return NULL;
        }
    }

    uint32_t sq_head_before = __atomic_load_n(q->ring.sq_head, __ATOMIC_ACQUIRE);
    int sub_rc = ring_submit_all(&q->ring, (uint32_t)q->queue_depth, 0U, 0U);
    int sub_err = errno;
    uint32_t actually_submitted = __atomic_load_n(q->ring.sq_head, __ATOMIC_ACQUIRE) - sq_head_before;
    if (actually_submitted > (uint32_t)q->queue_depth) {
        actually_submitted = (uint32_t)q->queue_depth;
    }
    q->in_flight_fetches = actually_submitted;

    if (sub_rc < 0) {
        (void)bs3_ublk_queue_abandon(q);
        g_bs3_ublk_saved_errno = sub_err;
        errno = sub_err;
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
    if (q->owner_tid != current_tid()) {
        errno = EPERM;
        return -1;
    }

    struct io_uring_cqe cqe;
    if (uring_wait_cqe(&q->ring, &cqe) < 0) {
        return -1;
    }
    if (q->in_flight_fetches > 0U) {
        q->in_flight_fetches--;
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

/* Non-blocking CQE poll for per-queue pipelining.
 * Returns:
 *   1 if a request descriptor was written into out_req (24 bytes LE),
 *   2 if the queue received UBLK_IO_RES_ABORT (-ENODEV) during teardown,
 *   0 if no CQE is ready right now,
 *  -1 on error (errno set).
 */
int bs3_ublk_queue_try_wait(void *q_ptr, uint8_t *out_req, size_t out_len) {
    struct bs3_ublk_queue *q = (struct bs3_ublk_queue *)q_ptr;
    if (q == NULL || out_req == NULL || out_len < BS3_UBLK_IO_REQ_WIRE_LEN) {
        errno = EINVAL;
        return -1;
    }
    if (q->owner_tid != current_tid()) {
        errno = EPERM;
        return -1;
    }

    uint32_t head = *q->ring.cq_head;
    uint32_t tail = __atomic_load_n(q->ring.cq_tail, __ATOMIC_ACQUIRE);
    if (head == tail) {
        /* Flush pending task work without waiting for completions. */
        if (ring_submit_all(&q->ring, 0U, 0U, IORING_ENTER_GETEVENTS) < 0) {
            return -1;
        }
        head = *q->ring.cq_head;
        tail = __atomic_load_n(q->ring.cq_tail, __ATOMIC_ACQUIRE);
        if (head == tail) {
            return 0;
        }
    }

    struct io_uring_cqe cqe;
    uint32_t mask = *q->ring.cq_mask;
    uint8_t *ptr = q->ring.cqes + (size_t)(head & mask) * q->ring.cqe_size;
    memcpy(&cqe, ptr, sizeof(cqe));
    __atomic_store_n(q->ring.cq_head, head + 1U, __ATOMIC_RELEASE);
    if (q->in_flight_fetches > 0U) {
        q->in_flight_fetches--;
    }
    if (cqe.res == UBLK_IO_RES_ABORT) {
        return 2;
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
    if (q->owner_tid != current_tid()) {
        errno = EPERM;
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
    if (q->owner_tid != current_tid()) {
        errno = EPERM;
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
    if (q->owner_tid != current_tid()) {
        errno = EPERM;
        return -1;
    }
    if (queue_submit_io_cmd(q, UBLK_U_IO_COMMIT_AND_FETCH_REQ, tag, result) < 0) {
        return -1;
    }
    uint32_t sq_head_before = __atomic_load_n(q->ring.sq_head, __ATOMIC_ACQUIRE);
    int sub_rc = ring_submit_all(&q->ring, 1U, 0U, 0U);
    int sub_err = (sub_rc < 0) ? errno : 0;
    uint32_t submitted = __atomic_load_n(q->ring.sq_head, __ATOMIC_ACQUIRE) - sq_head_before;
    if (submitted > 1U) {
        submitted = 1U;
    }
    q->in_flight_fetches += submitted;
    if (sub_rc < 0) {
        errno = sub_err;
        return -1;
    }
    return 0;
}
