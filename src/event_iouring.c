/*
 * event_iouring.c: a COMPLETION-native io_uring backend.
 *
 * The completion event axis (completion.h) is natively a completion engine's home:
 * post an async op, drain finished ops. io_uring is a completion engine by construction
 * (submit SQEs, reap CQEs), so it is the truest fit for the axis, more than IOCP
 * (per-op OVERLAPPED bookkeeping) or the pollcomp facade (completion faked over poll()).
 *
 * This implements the same completion.h contract as event_iocp.c
 * (Windows) and event_pollcomp.c (portable poll facade). It reuses the platform-independent
 * completion driver (completion_core.c) VERBATIM (no #ifdef, no io_uring symbol leaks
 * into the driver) and is the first PRODUCTION (not test-facade) completion backend that
 * is CI-testable on Linux.
 *
 * This is the ONLY io_uring backend: BACKEND=iouring selects it. It is completion-native
 * (submit SQEs, reap CQEs), which benchmarks ~2–2.3× faster than a readiness-adapted
 * io_uring poll-multiplexer on both x86 and ARM (see
 * docs/archive/phases/phase8f5_iouring_default_migration_design.md).
 *
 * Model: each kl_internal_comp_post_* prepares an SQE (recv/send/accept/…) with the op pointer as
 * user_data and queues it; kl_internal_comp_drain submits the batch and waits, then for each CQE
 * recovers the op, maps cqe->res to a platform-independent KlCompletionEvent, and (for a
 * short write) re-prepares the remainder rather than completing. The kernel performs the
 * I/O into the op's buffers; the driver sees only high-level, completed events. A
 * readiness FD watch (kl_event_add with a tagged KlWatcher udata: thread-pool wakeup,
 * timer) is armed as a single-shot IORING_OP_POLL_ADD and surfaced as KL_COMP_WATCHER,
 * re-armed on each fire; how a completion backend watches readiness fds alongside
 * its completions is its own business, per the abstract contract.
 *
 * Two refinements: zero-copy sendfile via IORING_OP_SPLICE (file → pipe →
 * socket, no userspace copy of the body) and a registered send-buffer pool (small responses
 * go out via IORING_OP_WRITE_FIXED from kernel-pinned buffers, avoiding a per-send malloc).
 * Both degrade gracefully: a kernel without SPLICE falls back to pread+SEND, and a failed
 * buffer registration falls back to malloc+SEND.
 *
 * Kernel-feature note: single-shot accept + single-shot poll (re-armed) are used so the
 * backend runs on older kernels (multishot accept 5.19+, multishot poll 5.13+); prep_recv/
 * send/accept/cancel are 5.5–5.6+, splice 5.7+, registered buffers 5.1+. See
 * docs/archive/phases/phase8f_iouring_completion_design.md.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE               /* pipe2 / splice (zero-copy sendfile) */
#endif
#include <keel/event.h>
#include "event_builtin.h"
#include <keel/event_ctx.h>      /* KlEventCtx (->loop._backend): neutral accept/dgram ctx */
#include <keel/stream_detail.h>  /* KlStream layout: fd / alloc / ctx (recv/send/sendfile) */
#include "udp_cmsg.h"            /* KL_UDP_RX_CTRL_SIZE, kl_internal_udp_parse_local: pktinfo local addr (POSIX) */
#include "dgram_send_classify.h" /* kl_dgram_send_err_is_per_datagram: a failed send's own errno */
#include "sockaddr_native.h"     /* KlSockAddr -> host sockaddr for the overlapped UDP send */
#include "event_caps.h"
#include "event_hangup.h"
#include "socket.h"              /* KlSocketProvider + KL_SOCK_CAP_OVERLAPPED + seam */
#include "completion.h"          /* the abstract axis this TU implements */
#include "completion_life.h"       /* stable-liveness token for completion ops (neutral) */
#include "platform.h"            /* kl_plat_file_pread: file body into the send buffer */

#include <liburing.h>
#include <poll.h>                /* POLLIN/POLLOUT: poll-add mask + CQE revents */
#include <sys/socket.h>          /* struct msghdr: UDP recvmsg/sendmsg */
#include <sys/uio.h>             /* struct iovec */
#include <sys/resource.h>        /* getrlimit(RLIMIT_MEMLOCK): gate the registered pool */
#include <fcntl.h>               /* pipe2, O_NONBLOCK: splice pipe */
#include <unistd.h>              /* close: splice pipe */
#include <string.h>
#include <errno.h>
#include <stdint.h>              /* SIZE_MAX: sendfile buffer overflow guard */
#include <time.h>
#include <stdatomic.h>           /* the retained-state list (loops close on any thread) */
#include <signal.h>              /* SIGPIPE blocked in the closing thread while it retires */
#include <pthread.h>             /* pthread_sigmask */

#define KL_IOU_RING_SIZE  1024                /* SQ/CQ depth: 256 conns × ~1 in-flight op + slack */

/* Registered send-buffer pool: small responses copy into a pre-registered,
 * kernel-pinned buffer and go out via IORING_OP_WRITE_FIXED: no per-send malloc, no
 * per-op buffer mapping. Larger responses fall back to a malloc'd buffer + IORING_OP_SEND.
 * The pool is pinned memlock (RLIMIT_MEMLOCK), so keep it modest: 256 KiB covers the common
 * small-response hot path without starving a process that spins up many loops (an oversized
 * pool makes io_uring_queue_init fail for later loops in a test process). Registration
 * failure degrades to malloc + SEND. */
#define KL_IOU_REG_BUFS    16u                /* number of fixed send buffers */
#define KL_IOU_REG_BUFSZ   (16u * 1024u)      /* size of each fixed send buffer (→ 256 KiB pool) */
/* Register the pinned send-buffer pool only when RLIMIT_MEMLOCK is at least this generous
 * (or unlimited). Below it, the environment is memlock-constrained (containers/k8s/CI) and
 * pinning would risk io_uring_queue_init ENOMEM across many loops; skip the pool instead. */
#define KL_IOU_REGBUF_MIN_MEMLOCK  (64u * 1024u * 1024u)   /* 64 MiB */
#define KL_IOU_SPLICE_CHUNK (64u * 1024u)     /* file→pipe splice chunk (default pipe capacity) */
/* The longest single send SQE. sqe->len is 32 bits, so a remainder of 4 GiB or more would be
 * truncated (exactly 4 GiB to 0); 0x7ffff000 is also the most one send(2) moves on Linux. A longer
 * send goes out as several, by the partial-send re-prep. */
#define KL_IOU_SEND_MAX     ((size_t)0x7ffff000u)

/* Op kind. The FIRST field of both KlIouOp and KlIouWatch is this enum, so a CQE's
 * user_data can be discriminated by reading *(IouOpType*). IOU_WATCH tags a poll-add. */
typedef enum {
    IOU_ACCEPT, IOU_READ, IOU_WRITE, IOU_SENDFILE,
    IOU_DGRAM_RECV, IOU_DGRAM_SEND, IOU_WATCH,
    IOU_CONNECT   /* outbound connect: IORING_OP_CONNECT */
} IouOpType;

/* One in-flight async op: its buffers stay valid until the CQE arrives. */
typedef struct KlIouOp {
    IouOpType      type;                  /* MUST be first (CQE discriminator) */
    struct KlIouOp *next;
    KlAllocator   *alloc;
    KlSocketHandle fd;
    KlStream      *stream;               /* READ / WRITE / SENDFILE target (raw transport) */
    /* Datagram ops (IOU_DGRAM_RECV/_SEND): the transport-neutral stable-liveness token, retained at
     * post so the op NEVER dereferences the transport owner afterwards (the owner may be freed while this op is
     * in flight). The recv buffer + capture flags are COPIED at post (into buf/buflen/dg_pktinfo/
     * dg_gro) so the completion touches only the op. */
    KlCompLife   *life;
    int            dg_pktinfo;            /* UDP_RECV: capture pktinfo local addr */
    int            dg_gro;                /* UDP_RECV: capture GRO segment size */
    int            dg_tos;                /* UDP_RECV: capture received TOS byte */
    void          *buf;                   /* READ / UDP_RECV: receive buffer (pinned by `life`) */
    size_t         buflen;
    char          *sendbuf;               /* WRITE/UDP_SEND: owned copy.
                                           * With reg_idx >= 0 it borrows a registered buffer. */
    size_t         sendcap;               /* malloc'd size of sendbuf (0 if borrowed/registered) */
    size_t         send_total, send_done; /* partial-send tracking (<= sendcap) */
    int            reg_idx;               /* registered send-buffer index, or -1 */
    /* SENDFILE splice state: head SEND, then file→pipe→socket zero-copy. */
    int            sf_stage;              /* 0 = head, 1 = splice-in, 2 = splice-out */
    int            file_fd;               /* borrowed (response owns/closes it) */
    int            pipe_rd, pipe_wr;      /* per-op pipe (-1 until first splice) */
    uint64_t       file_count, file_off;  /* file bytes total + progress */
    size_t         pipe_len;              /* bytes currently buffered in the pipe */
    size_t         sent_total;            /* total bytes to report on WRITE completion */
    struct msghdr  msgh;                  /* UDP: recvmsg/sendmsg header */
    struct iovec   msgiov;                /* UDP: single iovec */
    /* _Alignas: typed struct cmsghdr accesses (recv pktinfo parse + send control build) require
     * cmsghdr alignment; a plain unsigned char[] is only byte-aligned. Dual-use (recv + send). */
    _Alignas(struct cmsghdr) unsigned char udp_ctrl[KL_UDP_RX_CTRL_SIZE]; /* UDP recv pktinfo / send cmsg */
    struct sockaddr_storage peer;         /* ACCEPT peer / UDP addr (msg_name) / CONNECT dest */
    socklen_t      peer_len;
    union {
        void              *watcher_udata;   /* CONNECT: the client's tagged KlWatcher */
    };
    int            aborted;               /* cancelled (idle timeout): deliver as error */
    int            cancel_unsent;         /* aborted, but no SQE was free for its ASYNC_CANCEL:
                                           * re-posted at the next drain (iou_post_unsent_cancels) */
    int            retire_cancel;         /* loop close: an ASYNC_CANCEL for it is still to be queued */
    int            neutered;              /* its unconsumed SQE became a NOP: its CQE's res is the NOP's */
} KlIouOp;

/* A registered readiness watch. Armed as a single-shot POLL_ADD; re-armed on each
 * fire. Its FIRST field is IOU_WATCH so a poll CQE's user_data is recognised. */
typedef struct KlIouWatch {
    IouOpType         type;               /* == IOU_WATCH (MUST be first) */
    struct KlIouWatch *next;
    KlSocketHandle     fd;
    KlEventMask        mask;
    void              *udata;             /* the tagged KlWatcher pointer */
    int                armed;             /* a POLL_ADD is outstanding for this watch */
    int                removed;           /* kl_event_del pending: free on its CQE */
    int                remove_unsent;     /* the POLL_REMOVE found no SQE: posted at the next drain */
    int                arm_unsent;        /* a DEFERRED arm: the registration is accepted but its POLL_ADD
                                           * found no SQE; the first drain that obtains an SQE posts it,
                                           * once, before it waits (iou_post_unsent_arms), or teardown
                                           * drops it */
    int                retire_cancel;     /* loop close: an ASYNC_CANCEL for it is still to be queued */
} KlIouWatch;

typedef struct KlIouState {
    struct io_uring ring;
    KlAllocator    *alloc;
    KlIouOp        *ops;                   /* in-flight op list (for cancel + cleanup) */
    KlIouWatch     *watches;               /* registered readiness watches */
    KlSocketHandle  listen_fd;
    int             accept_pending;        /* one accept op outstanding at a time */
    int             primed;
    /* Registered send-buffer pool: WRITE_FIXED for small responses. */
    unsigned char  *reg_block;             /* one contiguous KL_IOU_REG_BUFS × BUFSZ block */
    struct iovec    reg_iov[KL_IOU_REG_BUFS];
    int             reg_free[KL_IOU_REG_BUFS];  /* free-list stack of buffer indices */
    int             reg_free_count;
    int             reg_ok;                /* buffers registered; else always malloc+SEND */
    int             has_splice;            /* IORING_OP_SPLICE supported; else pread+SEND */
    struct KlIouState *retained_next;      /* retained after an unestablished retirement (close) */
    pid_t              owner_pid;          /* the process that created the ring (and submits to it) */
    int                skip_cancel_cqe;    /* IORING_FEAT_CQE_SKIP: successful cancels post no CQE */
    int                cq_dropped;         /* the kernel reported a dropped CQE (-EBADR): latched */
    int                forked;             /* latched: this process does not own the ring (a fork()ed
                                            * child); every submission is refused */
    int                teardown;           /* latched by teardown begin in the owner: a full SQ is never
                                            * flushed to make room (see iou_sqe) */
#ifdef KEEL_IOURING_TEST_HOOKS
    int             test_fail_next_sqe;    /* test-only: N forced iou_sqe()==NULL (SQ-exhaustion sim) */
    size_t          test_send_cap;         /* test-only: per-SQE send length cap override (0 = none) */
    size_t          test_send_prepared_max;/* test-only: largest send length prepared so far */
    int             test_send_res0_next;   /* test-only: N forced 0 results on a send CQE */
    int             test_submit_rc_next;   /* test-only: one forced submit return (0 = none) */
    int             test_submit_skip_rc;   /* test-only: the next drain skips the kernel call and
                                            * takes this as its result (0 = none) */
#endif
} KlIouState;

/* A fork()ed child shares the parent's ring: the SQ and CQ memory, and the kernel's requests, which
 * read and write the PARENT's memory and which the parent reaps. A child that tears down the loop it
 * inherited must not queue SQEs into that shared array (they would overwrite slots the parent is
 * filling, and the parent would then run the child's request with a user_data in the child's heap),
 * submit, cancel or reap. Ownership is established ONCE per teardown, by one getpid comparison, and
 * latched in st->forked:
 *  - at kl_event_ctx_teardown_begin (iou_teardown_begin), which a free calls before any application
 *    callback it runs, so a post from such a callback (an on_cancel that writes) is refused;
 *  - again at each teardown entry point (watch add/mod/del, cancel, the accept shutdown, the drain,
 *    the close), for an embedder that frees objects without calling it first.
 * iou_sqe then refuses with one load and no syscall; every caller already handles a NULL SQE as an
 * ordinary failure. The per-op post paths never call getpid. */
static int iou_forked_copy(KlIouState *st) {
    if (!st->forked && getpid() != st->owner_pid) st->forked = 1;
    return st->forked;
}

/* Teardown begins (kl_event_ctx_teardown_begin). From here on:
 *  - a fork()ed child: every submission is refused (st->forked), and the shared SQ is left alone;
 *  - the owner: nothing queued is dropped (a server's last response still goes out with the next
 *    drain), but teardown never flushes the queue on its own (the accept shutdown does submit it, but
 *    only after it has neutered its queued accepts): iou_sqe no longer submits a full SQ to
 *    make room, since the queue may hold requests whose descriptors the teardown has since closed
 *    and whose numbers may be reused. What is still queued at the close is neutered there; a queued
 *    accept is neutered by the accept shutdown, before the listen descriptor's number can matter. */
static void iou_teardown_begin(struct KlEventCtx *ctx) {
    KlIouState *st = ctx->loop._backend;
    if (!st || iou_forked_copy(st)) return;
    st->teardown = 1;
    /* A deferred arm names its descriptor by number, and teardown may close that descriptor before the
     * next drain; it is dropped, not posted (the watch stays registered and unarmed until it is
     * deleted). A fork()ed child never posts one: its drain refuses before it gets there. */
    for (KlIouWatch *w = st->watches; w; w = w->next) w->arm_unsent = 0;
}

/* ── SQE helper: flush the SQ if it is full, then retry once. ─────────── */
static struct io_uring_sqe *iou_sqe(KlIouState *st) {
    if (st->forked) return NULL;           /* a fork()ed child: the ring is the parent's */
#ifdef KEEL_IOURING_TEST_HOOKS
    /* Deterministically simulate submission-queue exhaustion for the L2 regression test:
     * return NULL as if no SQE were available, without touching the real ring. */
    if (st->test_fail_next_sqe > 0) { st->test_fail_next_sqe--; return NULL; }
#endif
    struct io_uring_sqe *sqe = io_uring_get_sqe(&st->ring);
    if (!sqe) {
        /* Once teardown has begun, a full SQ is never flushed to make room: the queue may hold
         * requests whose descriptors the teardown has closed (and whose numbers may be reused) since
         * they were queued. The caller fails or defers as for any missing SQE; the drain still
         * submits the queue, and the close neuters what is left. */
        if (st->teardown) return NULL;
        io_uring_submit(&st->ring);        /* drain queued SQEs to free ring slots */
        sqe = io_uring_get_sqe(&st->ring);
    }
    return sqe;
}

#ifdef KEEL_IOURING_TEST_HOOKS
/* Test-only seam (compile-time-guarded, so production carries neither the field above nor this
 * symbol): make the next `count` io_uring SQE acquisitions fail, simulating SQ exhaustion at a
 * post. Used by tests/test_iouring_sqe_fail.c to drive the initial-post !sqe failure path. */
void kl_iou_test_fail_next_sqe(struct KlEventCtx *ctx, int count) {
    KlIouState *st = ctx->loop._backend;
    st->test_fail_next_sqe = count;
}

/* Test-only: override the per-SQE send length cap (0 restores the production value), so a send far
 * below 4 GiB exercises the same split a 4 GiB remainder takes; and read back the largest send
 * length prepared since the override. */
void kl_iou_test_send_cap(struct KlEventCtx *ctx, size_t cap) {
    KlIouState *st = ctx->loop._backend;
    st->test_send_cap = cap;
    st->test_send_prepared_max = 0;
}
size_t kl_iou_test_send_prepared_max(struct KlEventCtx *ctx) {
    const KlIouState *st = ctx->loop._backend;
    return st->test_send_prepared_max;
}

/* Test-only: report the next `count` send completions (that moved bytes) as 0 bytes, what the
 * kernel returns for a send prepared with a length of 0. */
void kl_iou_test_send_res0_next(struct KlEventCtx *ctx, int count) {
    KlIouState *st = ctx->loop._backend;
    st->test_send_res0_next = count;
}

/* Test-only: make the next drain's submit report `rc` (e.g. -EBUSY, as a kernel with a CQ overflow
 * backlog does) after it really submitted. */
void kl_iou_test_submit_rc_next(struct KlEventCtx *ctx, int rc) {
    KlIouState *st = ctx->loop._backend;
    st->test_submit_rc_next = rc;
}
/* Test-only: the next drain does not enter the kernel at all and takes `rc` as the submit result, as
 * a kernel that refuses at once (-EAGAIN while short of memory) would, with nothing waited for. */
void kl_iou_test_submit_skip_next(struct KlEventCtx *ctx, int rc) {
    KlIouState *st = ctx->loop._backend;
    st->test_submit_skip_rc = rc;
}
/* Test-only: how many requests the kernel has not consumed yet are of `opcode`; with `opcode` < 0,
 * of any opcode that names a descriptor (all but NOP, ASYNC_CANCEL and POLL_REMOVE). */
int kl_iou_test_unconsumed(struct KlEventCtx *ctx, int opcode) {
    KlIouState *st = ctx->loop._backend;
    struct io_uring_sq *sq = &st->ring.sq;
    int n = 0;
    for (unsigned i = io_uring_smp_load_acquire(sq->khead); i != sq->sqe_tail; i++) {
        unsigned op = sq->sqes[i & *sq->kring_mask].opcode;
        if (opcode >= 0 ? op == (unsigned)opcode
                        : (op != IORING_OP_NOP && op != IORING_OP_ASYNC_CANCEL &&
                           op != IORING_OP_POLL_REMOVE))
            n++;
    }
    return n;
}
#endif

static unsigned iou_poll_mask(KlEventMask mask) {
    unsigned e = 0;
    if (mask & KL_EVENT_READ)  e |= POLLIN;
    if (mask & KL_EVENT_WRITE) e |= POLLOUT;
    if (kl_hup_wanted(mask))   e |= POLLRDHUP;   /* hang-up watch: the FIN, never data */
    return e;
}

/* ── KlEventLoop lifecycle ───────────────────────────────────────────── */

/* Register the fixed send-buffer pool + probe splice support. Best-effort: on
 * failure the backend falls back to malloc+SEND / pread+SEND, so this never fails init.
 *
 * The registered pool (WRITE_FIXED fast path for small responses) pins
 * RLIMIT_MEMLOCK-accounted memory. In memlock-constrained environments (containers,
 * Kubernetes, and CI commonly cap it at a few MB) that pinning (multiplied across many
 * short-lived event loops, e.g. a test suite that builds a fresh KlEventCtx per case)
 * exhausts the limit, and since io_uring teardown reclaims memlock asynchronously, later
 * io_uring_queue_init() calls fail with ENOMEM. So only register the pool when memlock is
 * generous (unlimited, or comfortably above the pool); otherwise skip it and use the
 * malloc+SEND fallback (identical behavior, minus the WRITE_FIXED micro-optimization). */
static void iou_init_optim(KlIouState *st) {
    struct rlimit ml;
    int memlock_ample = getrlimit(RLIMIT_MEMLOCK, &ml) == 0 &&
                        (ml.rlim_cur == RLIM_INFINITY ||
                         ml.rlim_cur >= KL_IOU_REGBUF_MIN_MEMLOCK);
    st->reg_block = memlock_ample
        ? kl_malloc(st->alloc, (size_t)KL_IOU_REG_BUFS * KL_IOU_REG_BUFSZ)
        : NULL;
    if (st->reg_block) {
        for (unsigned i = 0; i < KL_IOU_REG_BUFS; i++) {
            st->reg_iov[i].iov_base = st->reg_block + (size_t)i * KL_IOU_REG_BUFSZ;
            st->reg_iov[i].iov_len  = KL_IOU_REG_BUFSZ;
        }
        if (io_uring_register_buffers(&st->ring, st->reg_iov, KL_IOU_REG_BUFS) == 0) {
            st->reg_ok = 1;
            for (unsigned i = 0; i < KL_IOU_REG_BUFS; i++)
                st->reg_free[i] = (int)(KL_IOU_REG_BUFS - 1 - i);   /* stack: pop 0 first */
            st->reg_free_count = (int)KL_IOU_REG_BUFS;
        } else {
            kl_free(st->alloc, st->reg_block, (size_t)KL_IOU_REG_BUFS * KL_IOU_REG_BUFSZ);
            st->reg_block = NULL;
        }
    }
    struct io_uring_probe *probe = io_uring_get_probe_ring(&st->ring);
    st->has_splice = probe && io_uring_opcode_supported(probe, IORING_OP_SPLICE);
    if (probe) io_uring_free_probe(probe);
}

int kl_event_init_builtin(KlEventLoop *loop) {
    KlIouState *st = kl_malloc(loop->alloc, sizeof(*st));
    if (!st) return -1;
    memset(st, 0, sizeof(*st));
    st->alloc = loop->alloc;
    st->listen_fd = KL_INVALID_SOCKET;
    st->owner_pid = getpid();
    /* No SQPOLL, and no request is queued with IOSQE_ASYNC, a link or a drain: every request is issued
     * inline by the io_uring_enter that submits it, which is when the kernel resolves its descriptor.
     * Rewriting an unconsumed SQE before that enter (iou_neuter_unconsumed) therefore keeps the
     * descriptor from ever being resolved. */
    if (io_uring_queue_init(KL_IOU_RING_SIZE, &st->ring, 0) < 0) {
        kl_free(loop->alloc, st, sizeof(*st));
        return -1;
    }
    iou_init_optim(st);
#if defined(IORING_FEAT_CQE_SKIP) && defined(IOSQE_CQE_SKIP_SUCCESS)
    st->skip_cancel_cqe = (st->ring.features & IORING_FEAT_CQE_SKIP) != 0;
#endif
    loop->_backend = st;
    return 0;
}

/* Connection fds are driven by posted ops, not readiness; for those (untagged udata)
 * add/mod/del are inert, as on IOCP/pollcomp. A TAGGED udata is a KlWatcher (thread-pool
 * wakeup, timer, generic FD watcher); register it and arm a single-shot POLL_ADD so
 * kl_internal_comp_drain relays its readiness as a KL_COMP_WATCHER. Keys on the shared LSB
 * watcher tag, not on anything io_uring-specific. */
/* Arm a single-shot POLL_ADD for the watch. Exactly one poll is outstanding per watch:
 * skip if one already is (a mask change while armed keeps the old poll, acceptable, our
 * completion watchers use a constant READ mask). The re-arm after each fire comes from
 * kl_watcher_rearm → kl_event_mod (kl_event_dispatch calls it), not from the drain. */
static int iou_arm_watch(KlIouState *st, KlIouWatch *w) {
    if (w->armed) return 0;
    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) return -1;
    io_uring_prep_poll_add(sqe, w->fd, iou_poll_mask(w->mask));
    io_uring_sqe_set_data(sqe, w);
    w->armed = 1;
    w->arm_unsent = 0;
    return 0;
}

/* Three outcomes of a registration on this backend, kept distinct (the contract on kl_watcher_add /
 * kl_watcher_mod, event_ctx.h):
 *  - SUCCESS: the POLL_ADD (or the poll update) is queued; the watch reports from the next drain.
 *    A poll update (an interest change on a watch whose poll is in flight, kernel 5.13 and later) is
 *    applied when the kernel processes it, asynchronously; on an older kernel it is refused there
 *    and the poll keeps its old mask until it fires.
 *  - DEFERRED: a registered watch with no poll in flight (the one-shot poll was consumed: inside its
 *    callback, or the dispatch re-arm after it) whose arm found no SQE. The change is accepted (0),
 *    recorded (arm_unsent), and the first drain that obtains an SQE for it posts the poll, once,
 *    before that drain waits, as it does a POLL_REMOVE that found no SQE (remove_unsent). Failing it instead left the watch linked and
 *    never armed: a dead watcher, and the dispatch re-arm's failure was not even reported.
 *  - TERMINAL failure (-1, nothing changed): a NEW watch whose first arm finds no SQE (it is freed
 *    again), an interest change on a watch whose poll is in flight with no SQE for the update (the
 *    poll and the record keep the old mask), an idle arm with no SQE once teardown has begun, or an
 *    allocation failure. A deferred arm still pending at teardown is dropped (iou_teardown_begin). */

int kl_event_add_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    if (!((uintptr_t)udata & 1)) return 0;   /* connection: posted ops, no readiness watch */
    KlIouState *st = loop->_backend;
    if (iou_forked_copy(st)) return -1;       /* a fork()ed child: the ring is the parent's */
    for (KlIouWatch *w = st->watches; w; w = w->next)
        if (w->fd == fd && !w->removed) { w->mask = mask; w->udata = udata; return 0; }  /* idempotent */
    KlIouWatch *w = kl_malloc(st->alloc, sizeof(*w));
    if (!w) return -1;
    memset(w, 0, sizeof(*w));
    w->type = IOU_WATCH;
    w->fd = fd;
    w->mask = mask;
    w->udata = udata;
    w->next = st->watches;
    st->watches = w;
    if (iou_arm_watch(st, w) < 0) { st->watches = w->next; kl_free(st->alloc, w, sizeof(*w)); return -1; }
    return 0;
}

int kl_event_mod_builtin(KlEventLoop *loop, KlSocketHandle fd, KlEventMask mask, void *udata) {
    if (!((uintptr_t)udata & 1)) return 0;
    KlIouState *st = loop->_backend;
    if (iou_forked_copy(st)) return 0;        /* a fork()ed child: the parent's poll stays as it is */
    for (KlIouWatch *w = st->watches; w; w = w->next)
        if (w->fd == fd && !w->removed) {
            if (!w->armed) {
                /* No poll in flight: arm the new mask now, or defer the arm to a later drain when no
                 * SQE is free (accepted: see "Three outcomes" above). Once teardown has begun a
                 * deferred arm would be dropped, so that is a terminal failure, with the record as
                 * it was. */
                const KlEventMask old_mask = w->mask;
                void *const old_udata = w->udata;
                w->mask = mask; w->udata = udata;
                if (iou_arm_watch(st, w) == 0) return 0;
                if (st->teardown) { w->mask = old_mask; w->udata = old_udata; return -1; }
                w->arm_unsent = 1;
                return 0;
            }
            if (w->mask == mask) {               /* mask unchanged: nothing to re-arm */
                w->udata = udata;
                return 0;
            }
            /* An in-flight single-shot poll carries the OLD mask; iou_arm_watch() would
             * no-op (its `if (w->armed) return 0`), leaving the new interest inert until
             * the old condition happens to fire, which for e.g. READ→WRITE on a
             * not-readable-but-writable fd is never. Atomically retarget the poll's event
             * mask (IORING_POLL_UPDATE_EVENTS, kernel ≥5.13): the poll keeps user_data = w
             * and will fire with the NEW mask. The update op's own CQE is tagged NULL so the
             * drain skips it (ud == 0). On an older kernel the update SQE is rejected with a
             * NULL-data (ignored) CQE and the poll keeps its old mask: the prior behaviour,
             * no regression. */
            struct io_uring_sqe *sqe = iou_sqe(st);
            /* No SQE: nothing changed. The record keeps the mask of the poll in flight, so a repeat
             * of this change is not mistaken for "unchanged" above and does issue the update. */
            if (!sqe) return -1;
            w->mask = mask; w->udata = udata;
            io_uring_prep_poll_update(sqe, (__u64)(uintptr_t)w, 0,
                                      iou_poll_mask(mask), IORING_POLL_UPDATE_EVENTS);
            io_uring_sqe_set_data(sqe, NULL);    /* sentinel: ignore the update's completion */
            return 0;
        }
    return kl_event_add_builtin(loop, fd, mask, udata);   /* not yet watched: add it */
}

int kl_event_del_builtin(KlEventLoop *loop, KlSocketHandle fd) {
    KlIouState *st = loop->_backend;
    if (iou_forked_copy(st)) {
        /* A fork()ed child: the poll is the parent's and never touches the child's memory, so the
         * child's copy of the watch is simply dropped. */
        for (KlIouWatch **link = &st->watches; *link; link = &(*link)->next)
            if ((*link)->fd == fd && !(*link)->removed) {
                KlIouWatch *w = *link;
                *link = w->next;
                kl_free(st->alloc, w, sizeof(*w));
                break;
            }
        return 0;
    }
    for (KlIouWatch *w = st->watches; w; w = w->next)
        if (w->fd == fd && !w->removed) {
            w->removed = 1;   /* add/mod skip it; a re-add of this fd allocates a fresh watch */
            if (w->armed) {
                /* A POLL_ADD is in the kernel. Cancel it; the poll's –ECANCELED CQE
                 * (data = w) unlinks + frees the watch in the drain. Freeing here would leave
                 * the kernel writing a CQE against freed memory. The watch stays LINKED so
                 * that if the loop closes first, kl_event_close retires it with the rest. */
                struct io_uring_sqe *sqe = iou_sqe(st);
                if (sqe) {
                    io_uring_prep_poll_remove(sqe, (__u64)(uintptr_t)w);
                    io_uring_sqe_set_data(sqe, NULL);   /* sentinel: ignore this CQE */
                } else {
                    /* No SQE: retried at the next drain. Dropping it left the poll in the kernel,
                     * holding the socket's file open after its descriptor was closed. */
                    w->remove_unsent = 1;
                }
            } else {
                /* No poll outstanding: unlink + free now. */
                for (KlIouWatch **link = &st->watches; *link; link = &(*link)->next)
                    if (*link == w) { *link = w->next; break; }
                kl_free(st->alloc, w, sizeof(*w));
            }
            return 0;
        }
    return 0;   /* not watched (a connection fd): nothing to do */
}

int kl_event_wait_builtin(KlEventLoop *loop, KlEvent *out, int max, int timeout_ms) {
    /* The server drives a completion loop via kl_internal_comp_drain (completion seam), not this
     * readiness call. Defined because the KlEventLoop API requires it. */
    (void)loop; (void)out; (void)max;
    if (timeout_ms > 0) {
        struct timespec ts = { timeout_ms / 1000, (long)(timeout_ms % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }
    return 0;
}

static void iou_op_free(KlIouOp *op) {
    /* A datagram op that still owns its token reference (dropped WITHOUT emitting an event: post-
     * failure unwind, an aborted op freed in the drain loop, or one retired by the loop close)
     * releases it here. Its final release frees the receive storage. iou_complete transfers the ref to
     * the event and NULLs op->life first, so an emitted op does not double-release. Non-datagram ops
     * carry op->life == NULL. */
    if (op->life) kl_internal_comp_life_release(op->life);
    /* A registered send buffer (reg_idx >= 0) is borrowed: its index is returned to the
     * pool at the completion/error site, not here; only a malloc'd sendbuf is freed. */
    if (op->sendbuf && op->reg_idx < 0) kl_free(op->alloc, op->sendbuf, op->sendcap);
    if (op->pipe_rd >= 0) close(op->pipe_rd);
    if (op->pipe_wr >= 0) close(op->pipe_wr);
    kl_free(op->alloc, op, sizeof(*op));
}

/* Allocate a zeroed op with the sentinel fields set (reg_idx / pipe / file fds are all
 * "unset" = -1, distinct from the valid 0 that memset would leave). */
static KlIouOp *iou_op_alloc(KlAllocator *alloc) {
    KlIouOp *op = kl_malloc(alloc, sizeof(*op));
    if (!op) return NULL;
    memset(op, 0, sizeof(*op));
    op->alloc = alloc;
    op->reg_idx = -1;
    op->pipe_rd = op->pipe_wr = -1;
    op->file_fd = -1;
    return op;
}

/* Registered send-buffer pool: pop/push a buffer index, or -1 if none free. */
static int iou_reg_acquire(KlIouState *st) {
    if (!st->reg_ok || st->reg_free_count == 0) return -1;
    return st->reg_free[--st->reg_free_count];
}
static void iou_reg_release(KlIouState *st, int idx) {
    if (idx >= 0 && st->reg_free_count < (int)KL_IOU_REG_BUFS)
        st->reg_free[st->reg_free_count++] = idx;
}

/* Relinquish an op's send buffer (return a registered buffer to the pool, or free a
 * malloc'd one) and null it so iou_op_free won't touch it. Idempotent. Called when a
 * send finishes (WRITE/SENDFILE) or when the SENDFILE head is done and the file phase
 * begins (the head buffer isn't needed during the splice). */
static void iou_send_release(KlIouState *st, KlIouOp *op) {
    if (op->reg_idx >= 0) { iou_reg_release(st, op->reg_idx); op->reg_idx = -1; }
    else if (op->sendbuf) kl_free(op->alloc, op->sendbuf, op->sendcap);
    op->sendbuf = NULL;
    op->sendcap = 0;
}

/* ── loop close: retire every posted operation before releasing its storage ──
 *
 * Invariant: no kernel operation keeps access to memory after that memory is released. Closing
 * the ring does not establish it: the kernel cancels poll-armed requests when the last reference
 * to the ring goes away, but a request already running on an io-wq worker (splice always, a recv
 * or send after an async-poll failure or many poll retries) is cancelled later, asynchronously,
 * and while anything else holds the ring file (a child forked without exec, a dup, a passed fd)
 * nothing is cancelled at all. So the close cancels every outstanding request itself and reaps
 * until each one has posted its terminal CQE. Only a retired op's storage is released.
 *
 * Accounting. Every tracked op has exactly one request in the kernel (or queued in the SQ ahead of
 * its cancel), and every armed watch one POLL_ADD. Each gets an IORING_OP_ASYNC_CANCEL keyed by its
 * user_data (supported since 5.5, unlike the 5.19 CANCEL_ANY/ALL flags). The cancel's own CQE
 * carries user_data 0 and is discarded whatever it reports: -ENOENT when the op completed first
 * (its normal CQE is in the CQ, or about to be), -EALREADY when it is running and will complete,
 * or an error. What retires an op is ITS CQE, matched by user_data against the tracked lists, and
 * only one without IORING_CQE_F_MORE (a multishot request keeps going while F_MORE is set; the
 * backend posts none today, the rule costs nothing). A CQE is recorded, never dispatched: no Keel
 * or application callback runs here, as kl_event_ctx_free promises. An accept that won its race
 * with the cancel delivers a descriptor nobody will own, so it is closed. A cancel is posted again
 * for every op still outstanding every KL_IOU_RETIRE_REPOST_MS, which covers a cancel that failed,
 * found no SQE, or was refused with the submission.
 *
 * Bound. Waits are KL_IOU_RETIRE_SLICE_MS slices of io_uring_wait_cqe_timeout, so EINTR, a refused
 * or partial submission and a full SQ all come back to the loop, overall KL_IOU_RETIRE_BOUND_MS.
 * Under supported conditions retirement takes microseconds: a poll-armed request is removed
 * synchronously by its cancel, and a request on an io-wq worker is flagged and its worker signalled,
 * which ends any interruptible wait (socket I/O, a splice blocked on a pipe or socket). 1 s is three
 * orders of magnitude above that and still a prompt teardown.
 *
 * When retirement is not established within the bound (a request in an uninterruptible wait, such
 * as a splice reading a file on a hung network filesystem; a ring that refuses submissions):
 *  - Storage the backend owns is retained, not released: the unretired ops with their send copies,
 *    sockaddr and msghdr storage, splice pipes and datagram token references (which pin a datagram
 *    receive buffer), the registered-buffer block, the watches and the ring itself, which stays
 *    open (closing it does not retire anything). The state goes on a process-lifetime list.
 *  - A posted stream receive targets the caller's buffer (KlStream read storage), which the backend
 *    cannot retain, and the owner frees it once the loop is closed. Its retirement is therefore
 *    mandatory: the close keeps cancelling and waiting past the bound until every such receive has
 *    retired. A receive is socket I/O, always interruptible, so its cancel is honoured promptly;
 *    the wait outlasts the bound only if the kernel fails to honour that cancel, or the ring can no
 *    longer be entered at all. */
#define KL_IOU_RETIRE_BOUND_MS   1000u
#define KL_IOU_RETIRE_SLICE_MS   20u
#define KL_IOU_RETIRE_REPOST_MS  100u

#ifdef KEEL_IOURING_TEST_HOOKS
/* Test-only (process-wide, since the state is gone after the close): perturb and observe the next
 * retirement. drop_rounds: that many cancel rounds are skipped (a cancel lost or failed); -1 skips
 * every round. eintr: that many waits report -EINTR without entering the kernel. refuse_submits:
 * that many submits report -EBUSY without entering the kernel. */
static struct {
    int drop_rounds, eintr, refuse_submits;
    int retired_ops, retired_watches, normal_completions, cancel_rounds, eintr_seen, retained;
    int fds_closed;
    int last_closed_fd;
    int no_skip;              /* successful cancels post their CQE even where the kernel can skip it */
    int cancel_res_retired;   /* ops retired on a -EALREADY / -ENOENT result: a cancel's, never an op's */
    uint64_t elapsed_ms;
} g_iou_retire_test;
/* Call after kl_iou_test_retire_perturb (which resets it). */
void kl_iou_test_retire_no_skip(void) { g_iou_retire_test.no_skip = 1; }
int kl_iou_test_retire_cancel_res(void) { return g_iou_retire_test.cancel_res_retired; }
void kl_iou_test_retire_fds_closed(int *count, int *last_fd) {
    *count = g_iou_retire_test.fds_closed;
    *last_fd = g_iou_retire_test.last_closed_fd;
}
void kl_iou_test_retire_perturb(int drop_rounds, int eintr, int refuse_submits) {
    memset(&g_iou_retire_test, 0, sizeof(g_iou_retire_test));
    g_iou_retire_test.drop_rounds = drop_rounds;
    g_iou_retire_test.eintr = eintr;
    g_iou_retire_test.refuse_submits = refuse_submits;
}
void kl_iou_test_retire_stats(int *retired_ops, int *retired_watches, int *normal_completions,
                              int *cancel_rounds, int *eintr_seen, int *retained,
                              uint64_t *elapsed_ms) {
    *retired_ops = g_iou_retire_test.retired_ops;
    *retired_watches = g_iou_retire_test.retired_watches;
    *normal_completions = g_iou_retire_test.normal_completions;
    *cancel_rounds = g_iou_retire_test.cancel_rounds;
    *eintr_seen = g_iou_retire_test.eintr_seen;
    *retained = g_iou_retire_test.retained;
    *elapsed_ms = g_iou_retire_test.elapsed_ms;
}
#define IOU_RETIRE_TEST(stmt) do { stmt; } while (0)
#else
#define IOU_RETIRE_TEST(stmt) do { } while (0)
#endif

/* Backend state whose retirement could not be established: kept reachable for the life of the
 * process (never released), so the kernel may still use every byte of it. */
static _Atomic(KlIouState *) iou_retained_states;
static void iou_retained_push(KlIouState *st) {
    KlIouState *head = atomic_load(&iou_retained_states);
    do st->retained_next = head;
    while (!atomic_compare_exchange_weak(&iou_retained_states, &head, st));
}

static uint64_t iou_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* A successful retirement cancel posts no CQE where the kernel can skip it (5.17+): that halves the
 * CQ load of a mass retirement. A failed one (-ENOENT, -EALREADY) still posts, with user_data 0. */
static void iou_retire_cancel_flags(const KlIouState *st, struct io_uring_sqe *sqe) {
    if (!st->skip_cancel_cqe) return;
#ifdef KEEL_IOURING_TEST_HOOKS
    if (g_iou_retire_test.no_skip) return;
#endif
#if defined(IOSQE_CQE_SKIP_SUCCESS)
    sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
#else
    (void)sqe;
#endif
}

/* SQEs the kernel has not consumed yet: queued after the last submit, or flushed to the ring by a
 * submit that took only part of it (there is no SQ polling thread, so nothing consumes them until the
 * next io_uring_enter). Their descriptors may have been closed, and the numbers reused by unrelated
 * sockets, since the op was posted: submitting them now would send, receive or accept on the wrong
 * socket (an accept on a reused number takes another listener's client). Each becomes a NOP that
 * keeps its user_data, so the op completes on the NOP's CQE without touching any descriptor. The op
 * is marked: a completion result is interpreted only as the operation that actually ran, so the
 * NOP's 0 is never read as the op's own (an accept "completing" with descriptor 0 would hand out,
 * and then close, the process's fd 0): a drained neutered op completes as cancelled. The loop close
 * neuters every descriptor request; the accept shutdown only the accepts; a cancel (iou_comp_cancel,
 * iou_comp_cancel_dgram) only the op it cancels (`only`), since its caller may close the descriptor
 * before the next drain submits the queue. A neutered POLL_ADD completes as a watch CQE with res 0,
 * which raises no event (and only the close neuters one, where the CQE just retires the watch). */
static void iou_neuter_unconsumed(KlIouState *st, KlIouOp *only, int accepts_only) {
    struct io_uring_sq *sq = &st->ring.sq;
    unsigned head = io_uring_smp_load_acquire(sq->khead);
    for (unsigned i = head; i != sq->sqe_tail; i++) {
        struct io_uring_sqe *sqe = &sq->sqes[i & *sq->kring_mask];
        __u64 ud = sqe->user_data;
        KlIouOp *op = NULL;
        if (only) {
            if (ud != (__u64)(uintptr_t)only) continue;
            op = only;
        } else if (ud != 0 && ud != LIBURING_UDATA_TIMEOUT) {
            for (KlIouOp *o = st->ops; o; o = o->next)
                if ((__u64)(uintptr_t)o == ud) { op = o; break; }
        }
        if (accepts_only && !(op && op->type == IOU_ACCEPT)) continue;
        /* A cancel or a poll remove/update names a request by user_data, never a descriptor, and
         * retirement may depend on it: it stays. */
        if (sqe->opcode == IORING_OP_ASYNC_CANCEL || sqe->opcode == IORING_OP_POLL_REMOVE ||
            sqe->opcode == IORING_OP_NOP)
            continue;
        io_uring_prep_nop(sqe);
        sqe->flags = 0;                             /* no link, drain, fixed-file or skip flag left */
        sqe->rw_flags = 0;
        sqe->user_data = ud;
        if (op) op->neutered = 1;
    }
}

/* Queue the cancels still owed. Stops at a full SQ: the submit in the caller frees slots, and the
 * rest are queued on the next pass. */
static void iou_retire_queue_cancels(KlIouState *st) {
    for (KlIouOp *o = st->ops; o; o = o->next) {
        if (!o->retire_cancel) continue;
        struct io_uring_sqe *sqe = io_uring_get_sqe(&st->ring);
        if (!sqe) return;
        io_uring_prep_cancel(sqe, o, 0);
        io_uring_sqe_set_data(sqe, NULL);           /* sentinel: the cancel's own CQE is discarded */
        iou_retire_cancel_flags(st, sqe);
        o->retire_cancel = 0;
    }
    for (KlIouWatch *w = st->watches; w; w = w->next) {
        if (!w->retire_cancel) continue;
        struct io_uring_sqe *sqe = io_uring_get_sqe(&st->ring);
        if (!sqe) return;
        io_uring_prep_cancel(sqe, w, 0);
        io_uring_sqe_set_data(sqe, NULL);
        iou_retire_cancel_flags(st, sqe);
        w->retire_cancel = 0;
    }
}

/* Owe a cancel for every request still outstanding. */
static void iou_retire_mark_all(KlIouState *st) {
    for (KlIouOp *o = st->ops; o; o = o->next) o->retire_cancel = 1;
    for (KlIouWatch *w = st->watches; w; w = w->next) w->retire_cancel = 1;
}

/* Record one CQE. Only a terminal CQE of a tracked op or watch retires it (unlinked and released
 * here, exactly once); sentinels and unknown user_data are skipped without being dereferenced. */
static void iou_retire_record(KlIouState *st, uint64_t ud, int res, unsigned flags) {
    if (ud == 0 || ud == LIBURING_UDATA_TIMEOUT) return;   /* cancel / update / remove / wait timeout */
    if (flags & IORING_CQE_F_MORE) return;                 /* multishot: the request is still live */
    for (KlIouOp **link = &st->ops; *link; link = &(*link)->next) {
        KlIouOp *op = *link;
        if ((uint64_t)(uintptr_t)op != ud) continue;
        *link = op->next;
        /* Only an accept reads its result here; a neutered op's result is the NOP's, never a
         * descriptor. Every other type is released whatever its result. */
        if (op->type == IOU_ACCEPT && res >= 0 && !op->neutered) {
            close(res);                                    /* accepted after all: nobody owns it */
            IOU_RETIRE_TEST(g_iou_retire_test.fds_closed++);
            IOU_RETIRE_TEST(g_iou_retire_test.last_closed_fd = res);
        }
        IOU_RETIRE_TEST(g_iou_retire_test.retired_ops++);
        IOU_RETIRE_TEST(if (res == -EALREADY || res == -ENOENT) g_iou_retire_test.cancel_res_retired++);
        IOU_RETIRE_TEST(if (res >= 0 && !op->neutered) g_iou_retire_test.normal_completions++);
        iou_op_free(op);       /* send copy (a registered buffer stays in the block), pipes, token ref */
        return;
    }
    for (KlIouWatch **link = &st->watches; *link; link = &(*link)->next) {
        KlIouWatch *w = *link;
        if ((uint64_t)(uintptr_t)w != ud) continue;
        *link = w->next;
        IOU_RETIRE_TEST(g_iou_retire_test.retired_watches++);
        IOU_RETIRE_TEST(if (res == -EALREADY || res == -ENOENT) g_iou_retire_test.cancel_res_retired++);
        kl_free(st->alloc, w, sizeof(*w));
        return;
    }
}

static void iou_retire_reap(KlIouState *st) {
    struct io_uring_cqe *cqe;
    unsigned head, seen = 0;
    io_uring_for_each_cqe(&st->ring, head, cqe) {
        iou_retire_record(st, io_uring_cqe_get_data64(cqe), cqe->res, cqe->flags);
        seen++;
    }
    io_uring_cq_advance(&st->ring, seen);
}

/* A posted stream receive targets storage the backend does not own: see the policy above. */
static int iou_has_caller_storage_op(const KlIouState *st) {
    for (const KlIouOp *o = st->ops; o; o = o->next)
        if (o->type == IOU_READ) return 1;
    return 0;
}

/* Cancel and reap until every posted request has retired. Returns 1 when it has, 0 when the bound
 * passed with only backend-owned storage still referenced (the caller then retains it). */
static int iou_retire_all(KlIouState *st) {
    /* A watch with no poll in the kernel has nothing to retire. */
    for (KlIouWatch **link = &st->watches; *link; ) {
        KlIouWatch *w = *link;
        if (w->armed) { link = &w->next; continue; }
        *link = w->next;
        kl_free(st->alloc, w, sizeof(*w));
    }
    iou_neuter_unconsumed(st, NULL, 0);
    uint64_t start = iou_now_ms(), next_round = start;
    for (;;) {
        iou_retire_reap(st);                               /* includes CQEs already in the CQ */
        if (!st->ops && !st->watches) return 1;
        uint64_t now = iou_now_ms();
        IOU_RETIRE_TEST(g_iou_retire_test.elapsed_ms = now - start);
        if (now - start >= KL_IOU_RETIRE_BOUND_MS && !iou_has_caller_storage_op(st)) return 0;
        if (now >= next_round) {                           /* first round, then a re-post each period */
            next_round = now + KL_IOU_RETIRE_REPOST_MS;
#ifdef KEEL_IOURING_TEST_HOOKS
            g_iou_retire_test.cancel_rounds++;
            if (g_iou_retire_test.drop_rounds < 0) { }          /* every round lost */
            else if (g_iou_retire_test.drop_rounds > 0) g_iou_retire_test.drop_rounds--;
            else
#endif
            iou_retire_mark_all(st);
        }
        iou_retire_queue_cancels(st);
        int r;
#ifdef KEEL_IOURING_TEST_HOOKS
        if (g_iou_retire_test.refuse_submits > 0) { g_iou_retire_test.refuse_submits--; r = -EBUSY; }
        else
#endif
        r = io_uring_submit(&st->ring);
        /* A partial or refused submission (-EBUSY / -EAGAIN while the CQ backlog is high, -EINTR)
         * leaves the rest in the SQ for the next pass; reaping below makes room. */
        (void)r;
        struct io_uring_cqe *cqe = NULL;
        struct __kernel_timespec ts = { .tv_sec = 0,
                                        .tv_nsec = (long long)KL_IOU_RETIRE_SLICE_MS * 1000000LL };
        int w;
#ifdef KEEL_IOURING_TEST_HOOKS
        if (g_iou_retire_test.eintr > 0) { g_iou_retire_test.eintr--; w = -EINTR; }
        else
#endif
        w = io_uring_wait_cqe_timeout(&st->ring, &cqe, &ts);
        if (w == -EINTR) IOU_RETIRE_TEST(g_iou_retire_test.eintr_seen++);
        else if (w < 0 && w != -ETIME) {
            /* The ring could not be entered (or refused at once): pace the loop instead of spinning.
             * -EBADR is the kernel reporting a CQE it dropped (a CQ overflow it could not allocate
             * for). The dropped CQE may have been an op's terminal one, so that op stays tracked:
             * kept past the bound if the backend owns its storage, and waited for without end if it
             * is a stream receive. Skipping the successful cancels' CQEs keeps the CQ far from
             * overflow in the first place. A drop reported to an earlier drain latched cq_dropped,
             * so every later drain failed and nothing above waited for the lost completion. */
            struct timespec pause = { 0, (long)KL_IOU_RETIRE_SLICE_MS * 1000000L };
            nanosleep(&pause, NULL);
        }
    }
}

/* While the close waits, the kernel runs the requests' pending task work on the thread that
 * SUBMITTED them: a send or WRITE_FIXED retried after its peer went away fails EPIPE there and raises
 * SIGPIPE, after a server has restored the disposition it ran under. So SIGPIPE is blocked in this
 * thread for the retirement, and one raised meanwhile is consumed, unless one was already pending
 * before; the process-wide disposition is never changed. Scope: this covers a close on the submitting
 * thread, Keel's model (the loop thread runs and frees the loop). A close on another thread leaves
 * the submitter's SIGPIPE to its own mask and disposition. A process-directed SIGPIPE that arrives
 * in the window, in a process where every other thread blocks SIGPIPE, is consumed with it. */
static int iou_retire_quiet(KlIouState *st) {
    sigset_t pipe_only, old, pend;
    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    int pending_before = (sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE) == 1);
    int masked = pthread_sigmask(SIG_BLOCK, &pipe_only, &old) == 0;
    int retired = iou_retire_all(st);
    if (masked) {
        if (!pending_before && sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE) == 1) {
            const struct timespec zero = { 0, 0 };
            while (sigtimedwait(&pipe_only, NULL, &zero) < 0 && errno == EINTR) { }
        }
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    }
    return retired;
}

/* Release the ops and watches without retiring them (a fork()ed child's copies only). */
static void iou_release_copies(KlIouState *st) {
    while (st->ops) { KlIouOp *n = st->ops->next; iou_op_free(st->ops); st->ops = n; }
    while (st->watches) { KlIouWatch *n = st->watches->next; kl_free(st->alloc, st->watches, sizeof(*st->watches)); st->watches = n; }
}

void kl_event_close_builtin(KlEventLoop *loop) {
    KlIouState *st = loop->_backend;
    if (!st) return;
    loop->_backend = NULL;
    if (iou_forked_copy(st)) {
        /* A fork()ed child freeing the loop it inherited. Its requests are the parent's: they use the
         * parent's memory and the parent reaps them from the shared CQ, so cancelling or reaping here
         * would end the parent's live operations and steal its completions. The child only drops its
         * mapping and descriptor (the parent still holds the ring, so nothing is cancelled) and frees
         * its own copies of the bookkeeping. No unregister either: the buffers are the parent's. */
        io_uring_queue_exit(&st->ring);
        iou_release_copies(st);
        if (st->reg_block)
            kl_free(st->alloc, st->reg_block, (size_t)KL_IOU_REG_BUFS * KL_IOU_REG_BUFSZ);
        kl_free(st->alloc, st, sizeof(*st));
        return;
    }
    if (!iou_retire_quiet(st)) {
        /* Retirement not established: release nothing the kernel may still reach (see above). */
        IOU_RETIRE_TEST(g_iou_retire_test.retained = 1);
        iou_retained_push(st);
        return;
    }
    /* Every request has retired, so no operation reaches any of this storage. Unregister the
     * pinned send buffers before releasing their block, so a ring kept alive by another holder no
     * longer maps it; if the kernel refuses, the block is kept rather than released. */
    int reg_released = !st->reg_ok || io_uring_unregister_buffers(&st->ring) == 0;
    io_uring_queue_exit(&st->ring);
    if (!reg_released) { iou_retained_push(st); return; }   /* keeps reg_block reachable */
    if (st->reg_block)
        kl_free(st->alloc, st->reg_block, (size_t)KL_IOU_REG_BUFS * KL_IOU_REG_BUFSZ);
    kl_free(st->alloc, st, sizeof(*st));
}

/* A completion loop over native fds: COMPLETION makes the capability negotiation require an
 * OVERLAPPED provider (kl_internal_socket_provider_iouring), which kl_internal_event_native_provider auto-
 * wires so a default-provider server/client is a drop-in. */
unsigned kl_event_caps_builtin(const KlEventLoop *loop) {
    (void)loop;
    return KL_EVENT_CAP_COMPLETION | KL_EVENT_CAP_NATIVE_FD | KL_EVENT_CAP_HANGUP;
}

/* The overlapped provider this completion loop needs, so a server/client that
 * configured no provider auto-wires it and a completion backend is a drop-in. */
const struct KlSocketProvider *kl_event_native_provider_builtin(const KlEventLoop *loop) {
    (void)loop;
    return kl_internal_socket_provider_iouring();
}

/* The overlapped socket provider: reuse the POSIX control-plane ops (close, the direct
 * send comp_tls_flush uses, tcp_nodelay, …) and add the OVERLAPPED capability the
 * negotiation keys on, so completion_core.c's kl_sock_* calls behave normally while the
 * loop advertises completion. io_uring uses real fds + the POSIX control plane. */
const KlSocketProvider *kl_internal_socket_provider_iouring(void) {
    static KlSocketProvider prov;
    const KlSocketProvider *posix = kl_socket_provider_posix();
    prov.ops = posix->ops;
    prov.context = posix->context;
    prov.capabilities = posix->capabilities | KL_SOCK_CAP_OVERLAPPED;
    prov.dgram = posix->dgram;   /* UDP config/opts (readiness dgram data-plane unused on this loop) */
    return &prov;
}

/* ── completion.h implementation (io_uring SQE/CQE mechanics) ─────────── */

static void iou_op_push(KlIouState *st, KlIouOp *op) {
    op->next = st->ops;
    st->ops = op;
}

static void iou_op_unlink(KlIouState *st, KlIouOp *op) {
    for (KlIouOp **link = &st->ops; *link; link = &(*link)->next)
        if (*link == op) { *link = op->next; return; }
}

static KlIouState *iou_state(KlStream *stream) { return stream->ctx->loop._backend; }

/* Raw receive: recv up to `cap` bytes into the caller-supplied `buf` on `stream`. No TLS /
 * connection-state knowledge; the HTTP adapter chose the buffer. */
static int iou_comp_post_recv(KlStream *stream, void *buf, size_t cap) {
    if (!buf || cap == 0) return -1;
    KlIouState *st = stream->ctx->loop._backend;
    KlIouOp *op = iou_op_alloc(stream->alloc);
    if (!op) return -1;
    op->stream = stream;
    op->fd = stream->fd;
    op->type = IOU_READ;
    op->buf = buf;
    op->buflen = cap;

    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) { iou_op_free(op); return -1; }
    io_uring_prep_recv(sqe, op->fd, op->buf, op->buflen, 0);
    io_uring_sqe_set_data(sqe, op);
    iou_op_push(st, op);
    return 0;
}

/* Prepare a send SQE for the unsent tail of a WRITE op. A registered send buffer
 * (reg_idx >= 0) goes out via WRITE_FIXED (kernel-pinned, zero per-op mapping); a malloc'd
 * buffer via plain SEND. Both handle partial sends by re-prep from send_done. */
static int iou_prep_send_tail(KlIouState *st, KlIouOp *op) {
    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) { op->aborted = 1; return -1; }   /* no slot: nothing queued for this op */
    void *p = op->sendbuf + op->send_done;
    size_t n = op->send_total - op->send_done;
    size_t cap = KL_IOU_SEND_MAX;
#ifdef KEEL_IOURING_TEST_HOOKS
    if (st->test_send_cap) cap = st->test_send_cap;
#endif
    if (n > cap) n = cap;                       /* the rest goes out after this part completes */
#ifdef KEEL_IOURING_TEST_HOOKS
    if (n > st->test_send_prepared_max) st->test_send_prepared_max = n;
#endif
    if (op->reg_idx >= 0)
        io_uring_prep_write_fixed(sqe, op->fd, p, (unsigned)n, 0, op->reg_idx);
    else
        io_uring_prep_send(sqe, op->fd, p, n, 0);
    io_uring_sqe_set_data(sqe, op);
    return 0;
}

/* ── zero-copy sendfile via splice (file → pipe → socket) ────────── */

static int iou_open_pipe(KlIouOp *op) {
    int pfd[2];
    if (pipe2(pfd, O_NONBLOCK | O_CLOEXEC) < 0) return -1;   /* never inherited by children */
    op->pipe_rd = pfd[0];
    op->pipe_wr = pfd[1];
    return 0;
}

/* Splice-in: file_fd (at file_off) → pipe_wr, up to one pipe-capacity chunk. flags=0
 * so io_uring waits asynchronously if the pipe is momentarily full (no busy error). */
static int iou_prep_splice_in(KlIouState *st, KlIouOp *op) {
    uint64_t chunk = op->file_count - op->file_off;
    if (chunk > KL_IOU_SPLICE_CHUNK) chunk = KL_IOU_SPLICE_CHUNK;
    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) { op->aborted = 1; return -1; }
    io_uring_prep_splice(sqe, op->file_fd, (int64_t)op->file_off, op->pipe_wr, -1,
                         (unsigned)chunk, 0);
    io_uring_sqe_set_data(sqe, op);
    op->sf_stage = 1;
    return 0;
}

/* Splice-out: pipe_rd → socket, up to the bytes currently buffered in the pipe.
 * flags=0 so io_uring waits for socket writability instead of returning EAGAIN. */
static int iou_prep_splice_out(KlIouState *st, KlIouOp *op) {
    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) { op->aborted = 1; return -1; }
    io_uring_prep_splice(sqe, op->pipe_rd, -1, op->fd, -1, (unsigned)op->pipe_len, 0);
    io_uring_sqe_set_data(sqe, op);
    op->sf_stage = 2;
    return 0;
}

/* Undo a just-posted send/sendfile op whose INITIAL submission could not obtain an SQE
 * (submission queue exhausted): unlink it, return its borrowed registered buffer / free its
 * sendbuf, and free the op. No SQE was queued, so no completion will ever arrive; the post
 * must fail (like the recv path on !sqe) so the driver closes the connection rather than
 * waiting forever on a completion that never comes. */
static void iou_post_undo(KlIouState *st, KlIouOp *op) {
    iou_op_unlink(st, op);
    iou_send_release(st, op);   /* reg buffer -> pool, or free the malloc'd sendbuf; NULLs it */
    iou_op_free(op);
}

static int iou_comp_post_send(KlStream *stream, const KlIoVec *iov, int iovcnt, size_t total) {
    KlIouState *st = iou_state(stream);
    KlIouOp *op = iou_op_alloc(stream->alloc);
    if (!op) return -1;
    op->type = IOU_WRITE;
    op->stream = stream;
    op->fd = stream->fd;
    op->send_total = total;

    /* Small response → a registered, kernel-pinned buffer + WRITE_FIXED (no per-send
     * malloc). Larger than a pooled buffer, or pool exhausted → malloc + SEND. */
    int idx = (total <= KL_IOU_REG_BUFSZ) ? iou_reg_acquire(st) : -1;
    if (idx >= 0) {
        op->reg_idx = idx;
        op->sendbuf = (char *)st->reg_iov[idx].iov_base;   /* borrowed */
    } else {
        op->sendcap = total ? total : 1;
        op->sendbuf = kl_malloc(stream->alloc, op->sendcap);
        if (!op->sendbuf) { op->sendcap = 0; iou_op_free(op); return -1; }
    }
    size_t off = 0;
    for (int i = 0; i < iovcnt; i++) {
        memcpy(op->sendbuf + off, iov[i].base, iov[i].len);
        off += iov[i].len;
    }
    iou_op_push(st, op);
    (void)iou_prep_send_tail(st, op);
    if (op->aborted) { iou_post_undo(st, op); return -1; }   /* SQ exhausted: fail the post */
    return 0;
}

/* Fallback for kernels without IORING_OP_SPLICE: pread the file body into a malloc'd send
 * buffer after the head, and send it as a plain WRITE. The response
 * owns file_fd and closes it (http_response.c), so pread is ownership-neutral. */
static int iou_post_sendfile_copy(KlStream *stream, KlIouState *st, const KlIoVec *head_iov,
                                  int head_n, size_t head_total, int file_fd, uint64_t count) {
    KlIouOp *op = iou_op_alloc(stream->alloc);
    if (!op) return -1;
    op->type = IOU_WRITE;
    op->stream = stream;
    op->fd = stream->fd;
    op->send_total = head_total + (size_t)count;
    op->sendcap = op->send_total ? op->send_total : 1;
    op->sendbuf = kl_malloc(stream->alloc, op->sendcap);
    if (!op->sendbuf) { op->sendcap = 0; iou_op_free(op); return -1; }
    size_t off = 0;
    for (int i = 0; i < head_n; i++) {
        memcpy(op->sendbuf + off, head_iov[i].base, head_iov[i].len);
        off += head_iov[i].len;
    }
    size_t got = 0;
    while (got < (size_t)count) {
        kl_ssize_t nr = kl_plat_file_pread(file_fd, op->sendbuf + head_total + got,
                                        (size_t)count - got, (long long)got);
        if (nr < 0) { if (errno == EINTR) continue; iou_op_free(op); return -1; }
        /* The file ended before `count`: it shrank after the response was sized. The body cannot
         * reach its declared length, so fail the post and let the connection close. */
        if (nr == 0) { iou_op_free(op); return -1; }
        got += (size_t)nr;
    }
    op->send_total = head_total + got;
    iou_op_push(st, op);
    (void)iou_prep_send_tail(st, op);
    if (op->aborted) { iou_post_undo(st, op); return -1; }   /* SQ exhausted: fail the post */
    return 0;
}

/* Post a response-head + file-body send. Zero-copy via splice: send the head, then
 * loop file → pipe → socket (no userspace copy of the file bytes). Falls back to
 * iou_post_sendfile_copy when the kernel lacks IORING_OP_SPLICE. */
static int iou_comp_post_sendfile(KlStream *stream, const KlIoVec *head_iov, int head_n,
                          size_t head_total, int file_fd, uint64_t count) {
    KlIouState *st = iou_state(stream);
    if (count > (uint64_t)(SIZE_MAX / 2) || head_total > SIZE_MAX / 2)
        return -1;                                   /* overflow guard */
    if (!st->has_splice)
        return iou_post_sendfile_copy(stream, st, head_iov, head_n, head_total, file_fd, count);

    KlIouOp *op = iou_op_alloc(stream->alloc);
    if (!op) return -1;
    op->type = IOU_SENDFILE;
    op->stream = stream;
    op->fd = stream->fd;
    op->file_fd = file_fd;
    op->file_count = count;
    op->sf_stage = 0;                                /* head first */

    /* The head rides a registered/malloc buffer as a normal partial-capable send. */
    op->send_total = head_total;
    int idx = (head_total <= KL_IOU_REG_BUFSZ) ? iou_reg_acquire(st) : -1;
    if (idx >= 0) { op->reg_idx = idx; op->sendbuf = (char *)st->reg_iov[idx].iov_base; }
    else {
        op->sendcap = head_total ? head_total : 1;
        op->sendbuf = kl_malloc(stream->alloc, op->sendcap);
        if (!op->sendbuf) { op->sendcap = 0; iou_op_free(op); return -1; }
    }
    size_t off = 0;
    for (int i = 0; i < head_n; i++) {
        memcpy(op->sendbuf + off, head_iov[i].base, head_iov[i].len);
        off += head_iov[i].len;
    }
    iou_op_push(st, op);
    (void)iou_prep_send_tail(st, op);                /* stage 0: send the head */
    if (op->aborted) { iou_post_undo(st, op); return -1; }   /* SQ exhausted: fail the post */
    return 0;
}

static int iou_comp_post_accept(struct KlEventCtx *ctx) {
    if (!ctx) return -1;
    KlIouState *st = ctx->loop._backend;
    if (st->accept_pending) return 0;                /* one accept outstanding is enough */
    KlIouOp *op = iou_op_alloc(st->alloc);
    if (!op) return -1;
    op->type = IOU_ACCEPT;
    op->fd = st->listen_fd;
    op->peer_len = sizeof(op->peer);
    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) { iou_op_free(op); return -1; }
    io_uring_prep_accept(sqe, op->fd, (struct sockaddr *)&op->peer, &op->peer_len, SOCK_CLOEXEC);
    io_uring_sqe_set_data(sqe, op);
    iou_op_push(st, op);
    st->accept_pending = 1;
    return 0;
}

static int iou_comp_post_dgram_recv(struct KlEventCtx *ctx, const KlDgramRecvOp *rop) {
    KlIouState *st = ctx->loop._backend;
    KlIouOp *op = iou_op_alloc(st->alloc);
    if (!op) return -1;                 /* nothing taken → caller releases its retained token ref */
    op->type = IOU_DGRAM_RECV;
    op->fd = rop->fd;
    op->peer_len = sizeof(op->peer);
    /* The receive buffer + capture flags travel in the descriptor; the op never dereferences a transport.
     * The buffer stays valid because the token ref (transferred below) pins it past the op's lifetime. */
    op->buf        = rop->buf;
    op->buflen     = rop->cap;
    op->dg_pktinfo = (rop->capture & KL_DGRAM_RX_PKTINFO) != 0;
    op->dg_gro     = (rop->capture & KL_DGRAM_RX_GRO)     != 0;
    op->dg_tos     = (rop->capture & KL_DGRAM_RX_TOS)     != 0;
    op->msgiov.iov_base = op->buf;
    op->msgiov.iov_len = op->buflen;
    op->msgh.msg_name = &op->peer;
    op->msgh.msg_namelen = sizeof(op->peer);
    op->msgh.msg_iov = &op->msgiov;
    op->msgh.msg_iovlen = 1;
    op->msgh.msg_control = op->udp_ctrl;          /* capture pktinfo (local addr) cmsg */
    op->msgh.msg_controllen = sizeof(op->udp_ctrl);
    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) { iou_op_free(op); return -1; }      /* life unset → no release */
    io_uring_prep_recvmsg(sqe, op->fd, &op->msgh, 0);
    io_uring_sqe_set_data(sqe, op);
    op->life = rop->life;               /* TRANSFERRED into the op (no retain, the caller retained) */
    iou_op_push(st, op);
    return 0;
}

static int iou_comp_post_dgram_send(struct KlEventCtx *ctx, const KlDgramSendOp *sop) {
    KlIouState *st = ctx->loop._backend;
    /* A passing shortage at the post (no memory for the op or its payload copy, no SQE even after a
     * submit) concerns this datagram only: KL_COMP_POST_DROPPED drops it and keeps the send side. */
    KlIouOp *op = iou_op_alloc(st->alloc);
    if (!op) return KL_COMP_POST_DROPPED;   /* nothing taken → caller releases its ref */
    op->type = IOU_DGRAM_SEND;
    op->fd = sop->fd;
    op->send_total = sop->len;
    op->sendcap = sop->len ? sop->len : 1;
    op->sendbuf = kl_malloc(st->alloc, op->sendcap);
    if (!op->sendbuf) {                     /* life unset → caller releases */
        op->sendcap = 0; iou_op_free(op); return KL_COMP_POST_DROPPED;
    }
    memcpy(op->sendbuf, sop->data, sop->len);   /* COPY payload before accept */
    /* Marshal the neutral dest to a host sockaddr for the overlapped sendmsg. */
    if (sop->dest && kl_sockaddr_family(sop->dest) != KL_AF_UNSPEC) {
        op->peer_len = kl_sockaddr_to_native(sop->dest, &op->peer);
        if (op->peer_len) {
            op->msgh.msg_name = &op->peer;
            op->msgh.msg_namelen = op->peer_len;
        }
    }
    op->msgiov.iov_base = op->sendbuf;
    op->msgiov.iov_len = sop->len;
    op->msgh.msg_iov = &op->msgiov;
    op->msgh.msg_iovlen = 1;
    /* Source-pin (src) / per-packet TOS control message: built into the op's control buffer (COPIED
     * before post returns; the overlapped sendmsg carries it, so no synchronous fallthrough / watcher). */
    if ((sop->src && kl_sockaddr_family(sop->src) != KL_AF_UNSPEC) || sop->tos >= 0) {
        struct sockaddr_storage sss;
        const struct sockaddr *src_sa = NULL;
        if (sop->src && kl_sockaddr_family(sop->src) != KL_AF_UNSPEC &&
            kl_sockaddr_to_native(sop->src, &sss))
            src_sa = (const struct sockaddr *)&sss;
        int fam = kl_internal_udp_send_family((int)op->fd,
                                     op->peer_len ? (struct sockaddr *)&op->peer : NULL, src_sa);
        if (fam < 0) { iou_op_free(op); return -1; }   /* undeterminable family → fail the post */
        size_t clen;
        if (kl_internal_udp_build_control(op->udp_ctrl, sizeof(op->udp_ctrl), src_sa, sop->tos, fam, &clen) != 0) {
            iou_op_free(op); return -1;   /* requested source-pin/TOS could not be built → fail the post */
        }
        if (clen) { op->msgh.msg_control = op->udp_ctrl; op->msgh.msg_controllen = clen; }
    }
    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) { iou_op_free(op); return KL_COMP_POST_DROPPED; }   /* life unset → caller releases */
    io_uring_prep_sendmsg(sqe, op->fd, &op->msgh, 0);
    io_uring_sqe_set_data(sqe, op);
    op->life = sop->life;               /* TRANSFERRED into the op (no retain) */
    iou_op_push(st, op);
    return 0;
}

/* Cancel the outstanding datagram op(s) of `kind` for `life`: mark aborted + post an
 * IORING_OP_ASYNC_CANCEL SQE (mirrors iou_comp_cancel). The op stays tracked until its (cancelled)
 * CQE drains and releases the token ref, so this is idempotent and does NOT release the ref here. */
static int iou_comp_cancel_dgram(struct KlEventCtx *ctx, KlCompLife *life, KlDgramOpKind kind) {
    KlIouState *st = ctx->loop._backend;
    if (iou_forked_copy(st)) return 0;        /* a fork()ed child: the requests are the parent's */
    IouOpType want = (kind == KL_DGRAM_OP_SEND) ? IOU_DGRAM_SEND : IOU_DGRAM_RECV;
    for (KlIouOp *o = st->ops; o; o = o->next)
        if (o->life == life && o->type == want && !o->aborted) {
            o->aborted = 1;
            /* Before any SQE is taken (iou_sqe may submit a full queue): a request of this op the
             * kernel has not consumed must never run. It becomes a NOP and the op completes as
             * cancelled; the cancel below then finds nothing, which is harmless. */
            iou_neuter_unconsumed(st, o, 0);
            struct io_uring_sqe *sqe = iou_sqe(st);
            if (sqe) {
                io_uring_prep_cancel(sqe, o, 0);
                io_uring_sqe_set_data(sqe, NULL);   /* sentinel: ignore the cancel CQE */
            } else {
                o->cancel_unsent = 1;               /* no SQE: re-posted at the next drain */
            }
        }
    return 0;
}

/* Classify retirement (§4.3): a matching op still tracked in st->ops is PENDING (its cancelled CQE
 * has not yet drained + released); none tracked means it physically retired. io_uring never
 * quarantines: absent a dropped CQE (-EBADR, a CQ overflow the kernel could not allocate for), a
 * posted op always yields a terminal CQE the drain reaps; after a drop the op stays PENDING. */
static KlDgramRetireResult iou_comp_retire_dgram(struct KlEventCtx *ctx, KlCompLife *life,
                                                 KlDgramOpKind kind, int *transport_err) {
    const KlIouState *st = ctx->loop._backend;
    IouOpType want = (kind == KL_DGRAM_OP_SEND) ? IOU_DGRAM_SEND : IOU_DGRAM_RECV;
    if (transport_err) *transport_err = 0;
    for (const KlIouOp *o = st->ops; o; o = o->next)
        if (o->life == life && o->type == want) return KL_DGRAM_RETIRE_PENDING;
    return KL_DGRAM_RETIRE_RETIRED;
}

/* Post an outbound connect via IORING_OP_CONNECT. The dest is marshalled into the op's
 * peer storage (kernel reads it until the CQE), which must stay valid; it lives in the op, so
 * it does. On completion iou_complete surfaces KL_COMP_CONNECT against the client's tagged
 * watcher; the client's he_on_writable re-checks SO_ERROR (getsockopt works after a connect
 * CQE regardless of success). Returns 0 on posted, -1 on a hard local failure. */
static int iou_comp_post_connect(struct KlEventCtx *ctx, KlSocketHandle fd,
                                 const KlSockAddr *addr, void *watcher_udata) {
    KlIouState *st = ctx->loop._backend;
    KlIouOp *op = iou_op_alloc(st->alloc);
    if (!op) return -1;
    op->type = IOU_CONNECT;
    op->fd = fd;
    op->watcher_udata = watcher_udata;
    op->peer_len = (addr && kl_sockaddr_family(addr) != KL_AF_UNSPEC)
                       ? kl_sockaddr_to_native(addr, &op->peer) : 0;
    if (op->peer_len == 0) { iou_op_free(op); return -1; }
    struct io_uring_sqe *sqe = iou_sqe(st);
    if (!sqe) { iou_op_free(op); return -1; }
    io_uring_prep_connect(sqe, fd, (struct sockaddr *)&op->peer, op->peer_len);
    io_uring_sqe_set_data(sqe, op);
    iou_op_push(st, op);
    return 0;
}

static int iou_comp_prime_accepts(struct KlEventCtx *ctx, KlSocketHandle listen_fd) {
    if (!ctx) return -1;
    KlIouState *st = ctx->loop._backend;
    if (st->primed) return 1;              /* setup already done: report the window */
    st->listen_fd = listen_fd;
    st->primed = 1;
    /* Post-driven, window 1: latch the listen fd and let the completion KlListener post the single
     * accept (reserve-before-post backpressure). No accept posted here; the listener arms it. */
    return 1;
}

/* Cancel pending ops on `fd` (idle-timeout sweep): mark aborted + prep_cancel so the
 * in-flight op completes promptly (–ECANCELED) and the driver releases the connection
 * through its normal completion path. Marking (not freeing) preserves the invariant that
 * a conn is released only from a completion; the op the driver waits on still completes,
 * and the kernel is done with its buffer before we free it. */
static void iou_comp_cancel(struct KlEventCtx *ctx, KlSocketHandle fd) {
    KlIouState *st = ctx->loop._backend;
    if (iou_forked_copy(st)) return;          /* a fork()ed child: the requests are the parent's */
    for (KlIouOp *o = st->ops; o; o = o->next)
        if (o->fd == fd && !o->aborted) {
            o->aborted = 1;
            /* Before any SQE is taken (iou_sqe may submit a full queue): a caller may close `fd`
             * right after this returns (the async client drops a racing connect so), and the next
             * drain would then submit a still-queued request against whatever socket reuses the
             * number. It becomes a NOP and the op completes as cancelled; the cancel below then
             * finds nothing, which is harmless. */
            iou_neuter_unconsumed(st, o, 0);
            struct io_uring_sqe *sqe = iou_sqe(st);
            if (sqe) {
                io_uring_prep_cancel(sqe, o, 0);
                io_uring_sqe_set_data(sqe, NULL);   /* sentinel: ignore the cancel CQE */
            } else {
                o->cancel_unsent = 1;               /* no SQE: re-posted at the next drain */
            }
        }
}

/* ── drain: submit the batch, reap CQEs, complete/re-prep ─────────────── */

/* Fill a completion event from a finished op + its cqe result. Returns 1 if `ev` was
 * written (op done → remove/free), 0 if the op made partial progress and was re-prepared
 * (keep it in-flight, no event). */
static int iou_complete(KlIouState *st, KlIouOp *op, int res, KlCompletionEvent *ev) {
    memset(ev, 0, sizeof(*ev));
    /* A neutered op's CQE is a NOP's: the operation never ran. It completes as cancelled, whatever
     * its type would make of the NOP's 0 (a connect "connected", a splice "socket closed"). */
    if (op->neutered) { res = -ECANCELED; op->aborted = 1; }
    switch (op->type) {
    case IOU_ACCEPT:
        st->accept_pending = 0;
        ev->kind = KL_COMP_ACCEPT;
        ev->target = NULL;   /* ACCEPT: server recovered from ctx at dispatch */
        /* Key ONLY on res: a cancelled accept usually completes -ECANCELED (res<0, no fd → ok=0),
         * but a cancel that races a successful accept still yields a real fd (res>=0). Deliver that
         * fd even though op->aborted is set, so the completion listener disposes it on its CLOSING
         * path (total accepted-fd ownership during shutdown) instead of leaking it. */
        if (res < 0) {
            ev->ok = 0;
            /* Out of descriptors or kernel memory: the connection is still queued, so an accept
             * posted again at once fails the same way. Flag it so the consumer waits first. */
            ev->resource_exhausted = (res == -EMFILE || res == -ENFILE || res == -ENOBUFS ||
                                      res == -ENOMEM);
            return 1;
        }
        ev->ok = 1;
        ev->accepted_fd = res;
        if (op->peer_len > 0)                    /* native → neutral once, at the seam */
            (void)kl_sockaddr_from_native(&ev->peer, (struct sockaddr *)&op->peer,
                                          op->peer_len);
        return 1;

    case IOU_READ:
        ev->kind = KL_COMP_READ;
        ev->target = op->stream;               /* raw bytes landed in the caller's buffer */
        /* The KL_COMP_READ contract: an error or a cancel fails (ok=0); res 0 on a live op is the
         * peer's FIN, an orderly end (ok=1, bytes 0). */
        if (op->aborted || res < 0) { ev->ok = 0; return 1; }
        ev->ok = 1;
        ev->bytes = (size_t)res;
        return 1;

    case IOU_WRITE:
        if (op->aborted || res < 0) {
            iou_send_release(st, op);
            ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 0;
            return 1;
        }
        if (res == 0 && op->send_done < op->send_total) {
            /* No progress on a non-empty send (what a 0-length SQE returns): re-preparing it would
             * loop forever, so fail the write. */
            iou_send_release(st, op);
            ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 0;
            return 1;
        }
        op->send_done += (size_t)res;
        op->stream->send_progress += (uint64_t)res;   /* a long send that moves is not idle */
        if (op->send_done < op->send_total) {         /* short write: send the tail */
            if (iou_prep_send_tail(st, op) == 0)
                return 0;                             /* still in flight, no event */
            /* No SQE for the tail: nothing is queued for this op, so it would never complete.
             * Fail it now (the driver closes the connection) rather than strand it. */
            iou_send_release(st, op);
            ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 0;
            return 1;
        }
        iou_send_release(st, op);                     /* return the registered buffer */
        ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 1;
        ev->bytes = op->send_total;
        return 1;

    case IOU_SENDFILE:
        if (op->aborted || res < 0) {
            iou_send_release(st, op);                 /* free head buf if error hit in stage 0 */
            ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 0;
            return 1;
        }
        if (op->sf_stage == 0) {                      /* head SEND (partial-capable) */
            if (res == 0 && op->send_done < op->send_total) {   /* no progress: fail, never loop */
                iou_send_release(st, op);
                ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 0;
                return 1;
            }
            op->send_done += (size_t)res;
            op->stream->send_progress += (uint64_t)res;
            if (op->send_done < op->send_total) {
                if (iou_prep_send_tail(st, op) == 0) return 0;
                goto sendfile_reprep_failed;          /* no SQE: fail now, never strand */
            }
            op->sent_total = op->send_total;          /* head bytes accounted */
            iou_send_release(st, op);                 /* head done: release its buffer */
            if (op->file_off >= op->file_count) {     /* empty body: response complete */
                ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 1;
                ev->bytes = op->sent_total; return 1;
            }
            if (iou_open_pipe(op) < 0) {              /* splice pipe */
                ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 0; return 1;
            }
            if (iou_prep_splice_in(st, op) == 0) return 0;   /* → stage 1 */
            goto sendfile_reprep_failed;
        }
        if (op->sf_stage == 1) {                      /* file → pipe (res = bytes buffered) */
            if (res == 0) {                           /* end of file before file_count: */
                ev->kind = KL_COMP_WRITE;             /* it shrank after sizing, so the body */
                ev->target = op->stream;              /* falls short of its length: fail */
                ev->ok = 0; return 1;
            }
            op->file_off += (uint64_t)res;
            op->pipe_len = (size_t)res;
            if (iou_prep_splice_out(st, op) == 0) return 0;  /* → stage 2 */
            goto sendfile_reprep_failed;
        }
        /* sf_stage == 2: pipe → socket (res = bytes delivered to the socket) */
        if (res == 0) {                               /* socket closed mid-transfer: stop */
            ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 1;
            ev->bytes = op->sent_total; return 1;
        }
        op->pipe_len -= (size_t)res;
        op->sent_total += (size_t)res;
        op->stream->send_progress += (uint64_t)res;
        if (op->pipe_len > 0) {                       /* drain the pipe */
            if (iou_prep_splice_out(st, op) == 0) return 0;
            goto sendfile_reprep_failed;
        }
        if (op->file_off < op->file_count) {          /* next chunk */
            if (iou_prep_splice_in(st, op) == 0) return 0;
            goto sendfile_reprep_failed;
        }
        ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 1;     /* file fully sent */
        ev->bytes = op->sent_total;
        return 1;
    sendfile_reprep_failed:
        /* A continuation found no SQE: nothing is queued for this op, so it would never complete.
         * Fail the response now (the driver closes the connection) rather than strand it. */
        iou_send_release(st, op);
        ev->kind = KL_COMP_WRITE; ev->target = op->stream; ev->ok = 0;
        return 1;

    case IOU_DGRAM_RECV:
        /* An ICMP report about an earlier send (connected socket) completes the recvmsg with
         * -ECONNREFUSED / -EHOSTUNREACH / ...: the kernel consumed it and nothing was received, so
         * re-issue the same op on the same buffer and wait for the next datagram. Each such
         * completion needs a fresh report, so this cannot spin. A cancelled op completes as usual;
         * so does one that finds no SQE (a failed receive, as before). */
        if (res < 0 && !op->aborted && kl_dgram_is_icmp_report(-res)) {
            struct io_uring_sqe *rsqe = iou_sqe(st);
            if (rsqe) {
                op->msgh.msg_namelen = sizeof(op->peer);
                op->msgh.msg_controllen = sizeof(op->udp_ctrl);
                op->msgh.msg_flags = 0;
                io_uring_prep_recvmsg(rsqe, op->fd, &op->msgh, 0);
                io_uring_sqe_set_data(rsqe, op);
                return 0;                        /* op stays tracked and in flight; no event */
            }
        }
        /* The buffer + flags were COPIED at post; the token ref pins the buffer past this op. Transfer
         * the token ref op → event (released after dispatch); NULL op->life so iou_op_free does not
         * double-release. Never dereference the transport owner. */
        ev->kind = KL_COMP_DGRAM_RECV;
        ev->life = op->life; op->life = NULL;
        ev->ok = (res >= 0);
        ev->bytes = (res > 0) ? (size_t)res : 0;
        ev->buf = op->buf;
        if (res >= 0 && op->msgh.msg_namelen > 0) /* source: native → neutral at the seam */
            (void)kl_sockaddr_from_native(&ev->peer, (struct sockaddr *)&op->peer,
                                          op->msgh.msg_namelen);
        if (res >= 0 && op->dg_pktinfo) {        /* local (dest) addr via pktinfo cmsg */
            struct sockaddr_storage local_ss;
            socklen_t local_len = kl_internal_udp_parse_local(&op->msgh, &local_ss);
            if (local_len)
                (void)kl_sockaddr_from_native(&ev->local,
                                              (struct sockaddr *)&local_ss, local_len);
        }
        ev->tos = -1;                            /* default "none"; parse only if requested */
        if (res >= 0) {
            if (op->dg_gro)                      /* GRO coalesced segment size */
                ev->gro_seg = kl_internal_udp_parse_gro(&op->msgh);
            if (op->dg_tos)                      /* received TOS/Traffic-Class byte */
                ev->tos = kl_internal_udp_parse_tos(&op->msgh);
            if (op->msgh.msg_flags & MSG_TRUNC)   /* datagram truncated to recv_buf */
                ev->truncated = 1;
        }
        return 1;

    case IOU_DGRAM_SEND:
        ev->kind = KL_COMP_DGRAM_SEND;
        ev->life = op->life; op->life = NULL;      /* transfer token ref op → event */
        ev->ok = (res >= 0);
        ev->bytes = (res > 0) ? (size_t)res : 0;
        /* Refused for a reason of this datagram alone (no route, an ICMP report, ...): drop it. */
        ev->dropped = (res < 0 && !op->aborted) ? kl_dgram_send_err_is_per_datagram(-res) : 0;
        return 1;

    case IOU_CONNECT:
        /* Connect finished. res == 0 → connected; res < 0 → -errno (e.g. -ECONNREFUSED).
         * Surface KL_COMP_CONNECT against the client's tagged watcher (aborted ops are dropped
         * in the drain loop, before this). io_uring reports the result in `res`, and SO_ERROR is
         * NOT reliably preserved after a failed IORING_OP_CONNECT, so encode the result in the
         * delivered mask (KL_EVENT_WRITE = connected, 0 = failed); the client's connect watcher
         * trusts this rather than re-reading SO_ERROR. */
        ev->kind = KL_COMP_CONNECT;
        ev->target = op->watcher_udata;
        ev->ok = (res == 0);
        ev->bytes = ev->ok ? (size_t)KL_EVENT_WRITE : 0;
        return 1;

    case IOU_WATCH:                                   /* handled in the drain loop */
        return 0;
    }
    return 0;
}

/* A cancel that found no free SQE was recorded rather than dropped: without it the op it targets
 * (a recv on a quiet socket, say) would never complete and the connection or datagram would never
 * retire. Post those cancels now; any still without an SQE wait for the next drain. */
static void iou_post_unsent_cancels(KlIouState *st) {
    for (KlIouOp *o = st->ops; o; o = o->next) {
        if (!o->cancel_unsent) continue;
        struct io_uring_sqe *sqe = iou_sqe(st);
        if (!sqe) return;
        io_uring_prep_cancel(sqe, o, 0);
        io_uring_sqe_set_data(sqe, NULL);           /* sentinel: ignore the cancel CQE */
        o->cancel_unsent = 0;
    }
    for (KlIouWatch *w = st->watches; w; w = w->next) {
        if (!w->remove_unsent) continue;
        if (!w->armed) { w->remove_unsent = 0; continue; }   /* the poll already completed */
        struct io_uring_sqe *sqe = iou_sqe(st);
        if (!sqe) return;
        io_uring_prep_poll_remove(sqe, (__u64)(uintptr_t)w);
        io_uring_sqe_set_data(sqe, NULL);           /* sentinel: ignore the remove CQE */
        w->remove_unsent = 0;
    }
}

/* Post the arms deferred for want of an SQE (kl_event_mod_builtin), before the drain waits, each once.
 * A removed or already armed watch needs none; one still without an SQE waits for a later drain. Once teardown
 * has begun none is posted (iou_teardown_begin dropped them; this keeps a later one from being
 * posted either). */
static void iou_post_unsent_arms(KlIouState *st) {
    for (KlIouWatch *w = st->watches; w; w = w->next) {
        if (!w->arm_unsent) continue;
        if (w->removed || w->armed || st->teardown) { w->arm_unsent = 0; continue; }
        if (iou_arm_watch(st, w) < 0) return;
    }
}

static int iou_comp_drain(struct KlEventCtx *ctx, KlCompletionEvent *out, int max, int timeout_ms) {
    KlIouState *st = ctx->loop._backend;
    /* A fork()ed child: submitting or reaping here would take the parent's completions. A loop error
     * ends whatever teardown loop or run is draining. */
    if (iou_forked_copy(st)) return -1;
    /* A dropped CQE (-EBADR) means some op will never complete: every later drain fails too, whether
     * or not the kernel reports the drop again, so no caller waits on a completion that cannot come
     * (the server's accept quiesce loops until its listener detaches). The close then retires what
     * it can and keeps the rest. */
    if (st->cq_dropped) return -1;
    iou_post_unsent_cancels(st);
    iou_post_unsent_arms(st);

    struct __kernel_timespec ts, *tsp = NULL;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long long)(timeout_ms % 1000) * 1000000LL;
        tsp = &ts;
    }

    /* Submit the queued SQEs and wait for at least one completion (or the timeout). */
    struct io_uring_cqe *cqe = NULL;
    int r;
#ifdef KEEL_IOURING_TEST_HOOKS
    if (st->test_submit_skip_rc) { r = st->test_submit_skip_rc; st->test_submit_skip_rc = 0; }
    else
#endif
    r = io_uring_submit_and_wait_timeout(&st->ring, &cqe, 1, tsp, NULL);
#ifdef KEEL_IOURING_TEST_HOOKS
    if (st->test_submit_rc_next) { r = st->test_submit_rc_next; st->test_submit_rc_next = 0; }
#endif
    /* -EBUSY / -EAGAIN: the kernel holds a CQ overflow backlog (5.5 to 5.18 with NODROP) or is short
     * of resources, and wants completions reaped before it takes more submissions. Not a loop
     * failure: reap below, and the unsubmitted SQEs go in on the next drain. The kernel returned at
     * once without waiting, so when there is nothing to reap the drain waits for one completion (or
     * the timeout) below instead of returning straight to a run loop that would call it again. */
    if (r == -EBADR) { st->cq_dropped = 1; return -1; }
    if (r < 0 && r != -ETIME && r != -EINTR && r != -EBUSY && r != -EAGAIN)
        return -1;
    int waited = 0;

    int count = 0;
reap:;
    unsigned seen = 0, head;
    io_uring_for_each_cqe(&st->ring, head, cqe) {
        if (count >= max) break;                      /* leave the rest for the next drain */
        uint64_t ud = io_uring_cqe_get_data64(cqe);
        int res = cqe->res;
        seen++;
        /* Skip sentinels: our cancel / poll_remove CQEs (user_data 0), and the internal
         * IORING_OP_TIMEOUT that submit_and_wait_timeout injects (LIBURING_UDATA_TIMEOUT
         * == (uint64_t)-1); dereferencing either as an op would crash. */
        if (ud == 0 || ud == (uint64_t)-1) continue;
        void *data = (void *)(uintptr_t)ud;

        if (*(IouOpType *)data == IOU_WATCH) {
            KlIouWatch *w = data;
            w->armed = 0;                             /* this single-shot poll is consumed */
            if (w->removed) {                         /* del's poll-cancel CQE: unlink + free */
                for (KlIouWatch **link = &st->watches; *link; link = &(*link)->next)
                    if (*link == w) { *link = w->next; break; }
                kl_free(st->alloc, w, sizeof(*w));
                continue;
            }
            if (res > 0) {                            /* poll fired: surface a watcher event */
                KlEventMask ready = 0;
                if (kl_hup_wanted(w->mask)) {
                    /* Hang-up watch (POLLRDHUP, no POLLIN): RDHUP is the FIN, ERR or HUP a reset.
                     * One-shot, and re-arming after a hang-up completes at once (measured): the
                     * consumer removes the watch once it has acted. */
                    ready = kl_hup_ready(res & POLLRDHUP, res & POLLHUP, res & POLLERR, 1);
                } else {
                    if (res & (POLLIN | POLLHUP | POLLERR)) ready |= KL_EVENT_READ;
                    if (res & POLLOUT) ready |= KL_EVENT_WRITE;
                }
                memset(&out[count], 0, sizeof(out[count]));
                out[count].kind = KL_COMP_WATCHER;
                out[count].target = w->udata;         /* the tagged KlWatcher */
                out[count].bytes = (size_t)ready;      /* carry the ready mask */
                out[count].ok = 1;
                count++;
            }
            /* No re-arm here: kl_event_dispatch → kl_watcher_rearm → kl_event_mod re-arms
             * the single-shot poll after the callback runs (the one-shot-backend contract). */
            continue;
        }

        KlIouOp *op = data;
        /* An aborted outbound connect: the client dropped this attempt (loser / failure
         * / deadline / cancel) via kl_internal_comp_cancel, which marked it aborted + prep_cancel; its
         * (detached) watcher is already gone. This is the -ECANCELED CQE; free the op WITHOUT
         * dispatching against the freed watcher. (The kernel is done with op->peer now.) */
        if (op->type == IOU_CONNECT && op->aborted) {
            iou_op_unlink(st, op);
            iou_op_free(op);
            continue;
        }
#ifdef KEEL_IOURING_TEST_HOOKS
        if (st->test_send_res0_next > 0 && res > 0 &&
            (op->type == IOU_WRITE || (op->type == IOU_SENDFILE && op->sf_stage == 0))) {
            st->test_send_res0_next--;
            res = 0;
        }
#endif
        if (iou_complete(st, op, res, &out[count])) {  /* op finished → emit + free */
            count++;
            iou_op_unlink(st, op);
            iou_op_free(op);
        }
        /* else: partial write re-prepared; op stays in-flight, no event */
    }
    io_uring_cq_advance(&st->ring, seen);
    if ((r == -EAGAIN || r == -EBUSY) && seen == 0 && !waited && timeout_ms != 0) {
        waited = 1;                                   /* once: a refused wait just returns */
        /* No timeout (tsp NULL) would make this an unbounded wait, and the refused submit may have
         * left nothing in flight to complete: bound it so the run loop can submit again. On a kernel
         * without IORING_FEAT_EXT_ARG, liburing implements the timed wait with a timeout SQE: while
         * the SQ is full it may return at once, so the loop spins (bounded per drain) until the
         * kernel accepts submissions again. */
        struct __kernel_timespec bounded = { .tv_sec = 0, .tv_nsec = 10 * 1000000LL };
        if (io_uring_wait_cqe_timeout(&st->ring, &cqe, tsp ? tsp : &bounded) == 0)
            goto reap;                                /* a completion arrived: reap it */
    }
    return count;
}

/* Teardown accept-side force-completion. Does NOT reap; the server drives the
 * drain (kl_internal_comp_run) so every dequeued CQE gets its normal routing (no completion lost). This only
 * GUARANTEES that every posted accept will complete: it UNCONDITIONALLY submits a cancel for each
 * IOU_ACCEPT (not relying on iou_comp_cancel having obtained an SQE: a full SQ could have skipped
 * one; a duplicate cancel is harmless, its CQE is an ignored NULL-data sentinel), ensuring an SQE
 * for each even under SQ pressure (iou_sqe flushes + retries; one more submit+get as a backstop),
 * then flushes. Returns 0, or -1 if a cancel SQE genuinely could not be obtained (the server then
 * skips the reap loop rather than block forever). */
static int iou_shutdown_accepts(struct KlEventCtx *ctx) {
    KlIouState *st = ctx->loop._backend;
    /* A fork()ed child: the accepts are the parent's. -1 ("cannot force") makes the server skip its
     * accept reap; the close then drops only the child's copies. */
    if (iou_forked_copy(st)) return -1;
    /* Before anything is flushed: an accept still queued would run against the listen descriptor the
     * server has already closed, whose number another listener may have taken. */
    iou_neuter_unconsumed(st, NULL, 1);
    for (KlIouOp *o = st->ops; o; o = o->next) {
        if (o->type != IOU_ACCEPT) continue;
        o->aborted = 1;
        struct io_uring_sqe *sqe = iou_sqe(st);          /* get_sqe, else submit + retry */
        if (!sqe) {
            if (io_uring_submit(&st->ring) < 0) return -1;   /* flush to free SQ slots */
            sqe = io_uring_get_sqe(&st->ring);
            if (!sqe) return -1;                          /* truly saturated: cannot guarantee */
        }
        io_uring_prep_cancel(sqe, o, 0);
        io_uring_sqe_set_data(sqe, NULL);                /* ignored cancel-completion sentinel */
    }
    /* Flush until EVERY queued SQE has actually been submitted; io_uring_submit may submit fewer
     * than are queued, so the guarantee is "sq_ready() reached 0", not "one submit returned >= 0".
     * A submit that makes no progress (<= 0 with entries still pending) means the force cannot be
     * guaranteed → -1, and the caller skips the reap loop rather than block on an un-cancelled op. */
    while (io_uring_sq_ready(&st->ring) > 0)
        if (io_uring_submit(&st->ring) <= 0) return -1;
    return 0;
}

/* ── Completion sub-vtable ─────────────────────────────────────────
 * Group this backend's completion primitives so the dispatch (completion_dispatch.c)
 * reaches them on the compiled-in path (kl_comp_ops_builtin) or through a runtime
 * provider (loop->ops->completion). No behavior change: same funcs, one hop away. */
static const KlCompletionOps iou_completion_ops = {
    iou_comp_drain, iou_comp_prime_accepts, iou_comp_post_recv, iou_comp_post_send,
    iou_comp_post_accept, iou_comp_post_sendfile, iou_comp_cancel,
    iou_comp_post_dgram_recv, iou_comp_post_dgram_send,
    iou_comp_cancel_dgram, iou_comp_retire_dgram, iou_comp_post_connect,
    iou_shutdown_accepts,
    KL_IOU_SEND_MAX,   /* send_max: one SQE's worth (a longer post is still taken, sent in parts) */
    iou_teardown_begin,
};

const KlCompletionOps *kl_comp_ops_builtin(void) { return &iou_completion_ops; }

/* Every object type this file places in memory obtained from a KlAllocator. */
KL_STATIC_ASSERT_ALLOC_ALIGN(KlIouOp);
KL_STATIC_ASSERT_ALLOC_ALIGN(KlIouState);
KL_STATIC_ASSERT_ALLOC_ALIGN(KlIouWatch);
