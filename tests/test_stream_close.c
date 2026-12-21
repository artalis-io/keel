/*
 * test_stream_close.c: graceful-close / confirmed-detachment lifecycle
 * (src/stream_close.h), exercised in isolation over the write machinery and the
 * read machinery with mock hooks (no live sockets).
 *
 * The single invariant under test: on_close (detachment) fires EXACTLY ONCE, and ONLY after BOTH
 * the receive (recv_inflight == 0) and the send (send_inflight == 0) operations are physically
 * retired: a merely logical close is never enough. Covers graceful drain, abortive cancel with
 * synchronous AND asynchronous cancel completion (obeying the arm-trampoline discipline), order
 * independence of the two retirements, queue draining, readiness flush retirement, write refusal
 * while closing, idempotence, and graceful→abortive escalation.
 */
#include "utest.h"
#include <keel/http_connection.h>
#include <keel/allocator.h>
#include "../src/stream_write.h"
#include "../src/stream_read.h"
#include "../src/stream_close.h"
#include <string.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

static KlAllocator g_alloc;   /* stable for the lifetime of the write queue (kl_drain stores it) */

/* ── Combined mock: read hooks + write submit + cancel hooks + detachment ──────────────────── */
typedef struct {
    KlStream *s;
    int  closed;                 /* on_close count (must end at exactly 1) */
    int  deliver_calls;
    int  arm_calls, disarm_calls;
    int  submit_calls;
    int  cancel_recv_calls, cancel_send_calls;
    int  cancel_recv_sync;       /* cancel_recv completes the recv inline (terminal) */
    int  cancel_send_sync;       /* cancel_send completes the send inline (failure/cancelled) */
    int  cancel_send_reentrant;  /* cancel_send reentrantly calls kl_stream_cancel(s) */
    int  closed_at_cancel;       /* snapshot of `closed` observed from inside a cancel hook */
    int  wblock;                 /* readiness writer: 1 = would-block (buffer), 0 = consume */
    int  wfail;                  /* readiness writer: 1 = fatal error (-1): the peer is gone */
    size_t wsent;
} LC;

static void lc_on_close(void *ctx) { LC *l = ctx; l->closed++; }
static void lc_deliver(void *ctx, const char *b, size_t n, int ok) {
    (void)b; (void)n; (void)ok; LC *l = ctx; l->deliver_calls++;
}
static int  lc_arm(void *ctx)    { LC *l = ctx; l->arm_calls++; return 0; }
static void lc_disarm(void *ctx) { LC *l = ctx; l->disarm_calls++; }
static int  lc_submit(void *ctx, const char *d, size_t n) {
    (void)d; (void)n; LC *l = ctx; l->submit_calls++; return 0;   /* submitted; test drives completion */
}
static kl_ssize_t lc_write(const char *d, size_t n, void *ctx) {
    (void)d; LC *l = ctx; if (l->wfail) return -1; if (l->wblock) return 0;
    l->wsent += n; return (kl_ssize_t)n;
}
static int lc_cancel_recv(void *ctx) {
    LC *l = ctx; l->cancel_recv_calls++;
    l->closed_at_cancel = l->closed;                  /* must still be 0 mid-cancel (deferred) */
    if (l->cancel_recv_sync) kl_stream_on_recv(l->s, 0, 0);       /* synchronous cancelled recv */
    return 0;
}
static int lc_cancel_send(void *ctx) {
    LC *l = ctx; l->cancel_send_calls++;
    l->closed_at_cancel = l->closed;
    if (l->cancel_send_sync) kl_stream_on_write_complete(l->s, 0); /* synchronous cancelled send */
    if (l->cancel_send_reentrant) kl_stream_cancel(l->s);         /* reentrant close from the hook */
    return 0;
}

/* Build a stream with a heap read_buf and a preallocated write queue. */
static void mk(KlStream *s, char **buf, LC *l) {
    g_alloc = kl_allocator_default();
    memset(s, 0, sizeof(*s));
    memset(l, 0, sizeof(*l));
    l->s = s;
    *buf = malloc(256);
    s->read_buf = *buf;
    s->read_cap = 256;
    kl_stream_write_init(s, &g_alloc, 4096);
}
static void mk_free(KlStream *s, char *buf) { kl_stream_write_free(s); free(buf); }

/* ── Tests ─────────────────────────────────────────────────────────────────────────────────── */

UTEST(stream_close, graceful_no_ops_detaches_immediately) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_close_state(&s), KL_STREAM_STATE_OPEN);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);           /* nothing outstanding, nothing queued */
    ASSERT_EQ(l.closed, 1);                            /* detaches synchronously */
    ASSERT_EQ(kl_stream_close_state(&s), KL_STREAM_STATE_CLOSED);
    ASSERT_EQ(kl_stream_is_detached(&s), 1);
    mk_free(&s, buf);
}

UTEST(stream_close, graceful_waits_for_recv_completion) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, /*completion=*/1, lc_deliver, lc_arm, lc_disarm, &l), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);            /* recv posted (in flight) */

    ASSERT_EQ(kl_stream_close_begin(&s), 0);           /* logical read close; recv still physical */
    ASSERT_EQ(l.closed, 0);                            /* NOT detached: recv op outstanding */
    ASSERT_EQ(kl_stream_close_state(&s), KL_STREAM_STATE_CLOSING);

    kl_stream_on_recv(&s, 5, 1);                       /* completion arrives after close → dropped */
    ASSERT_EQ(l.deliver_calls, 0);                     /* never delivered after close */
    ASSERT_EQ(l.closed, 1);                            /* recv retired → detached */
    ASSERT_EQ(kl_stream_is_detached(&s), 1);
    mk_free(&s, buf);
}

UTEST(stream_close, graceful_waits_for_send_completion) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, /*copying=*/0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "hello", 5), KL_STREAM_ACCEPTED);
    ASSERT_EQ(l.submit_calls, 1);                      /* one send in flight */

    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(l.closed, 0);                            /* send op still outstanding */

    ASSERT_EQ(kl_stream_on_write_complete(&s, 1), 0);  /* send retires, queue empties */
    ASSERT_EQ(l.closed, 1);                            /* detached */
    mk_free(&s, buf);
}

UTEST(stream_close, graceful_waits_for_both_recv_then_send) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, 1, lc_deliver, lc_arm, lc_disarm, &l), 0);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "hi", 2), KL_STREAM_ACCEPTED);

    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(l.closed, 0);
    kl_stream_on_recv(&s, 3, 1);                       /* recv retires first */
    ASSERT_EQ(l.closed, 0);                            /* send still outstanding */
    ASSERT_EQ(kl_stream_on_write_complete(&s, 1), 0);  /* send retires second */
    ASSERT_EQ(l.closed, 1);                            /* now detached */
    mk_free(&s, buf);
}

UTEST(stream_close, graceful_waits_for_both_send_then_recv) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, 1, lc_deliver, lc_arm, lc_disarm, &l), 0);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "hi", 2), KL_STREAM_ACCEPTED);

    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(kl_stream_on_write_complete(&s, 1), 0);  /* send retires first */
    ASSERT_EQ(l.closed, 0);                            /* recv still outstanding */
    kl_stream_on_recv(&s, 3, 1);                       /* recv retires second */
    ASSERT_EQ(l.closed, 1);
    mk_free(&s, buf);
}

UTEST(stream_close, graceful_drains_whole_queue_before_detach) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, /*copying=*/0), 0);  /* referencing */
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "AAAA", 4), KL_STREAM_ACCEPTED);   /* batch1 submitted */
    ASSERT_EQ((int)kl_stream_write(&s, "BBBB", 4), KL_STREAM_ACCEPTED);   /* batch2 queued behind */
    ASSERT_EQ(l.submit_calls, 1);

    ASSERT_EQ(kl_stream_close_begin(&s), 0);           /* graceful: must drain batch2 too */
    ASSERT_EQ(kl_stream_on_write_complete(&s, 1), 0);  /* batch1 done → pump batch2 */
    ASSERT_EQ(l.submit_calls, 2);
    ASSERT_EQ(l.closed, 0);                            /* queue not yet empty */
    ASSERT_EQ(kl_stream_on_write_complete(&s, 1), 0);  /* batch2 done → queue empty */
    ASSERT_EQ(l.closed, 1);                            /* fully drained → detached */
    mk_free(&s, buf);
}

UTEST(stream_close, readiness_recv_disarmed_then_flush_retires_send) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, /*completion=*/0, lc_deliver, lc_arm, lc_disarm, &l), 0);
    ASSERT_EQ(kl_stream_set_writer(&s, lc_write, &l), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);            /* READ interest armed */
    l.wblock = 1;                                      /* writer would-block → bytes buffered */
    ASSERT_EQ((int)kl_stream_write(&s, "queued", 6), KL_STREAM_ACCEPTED);
    ASSERT_GT((int)kl_stream_write_pending(&s), 0);

    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(l.disarm_calls, 1);                      /* readiness recv retired via disarm */
    ASSERT_EQ(l.closed, 0);                            /* graceful: queue still pending */

    l.wblock = 0;                                      /* socket writable now */
    ASSERT_EQ(kl_stream_flush(&s), 0);                 /* drains fully */
    ASSERT_EQ(l.closed, 1);                            /* write side retired → detached */
    mk_free(&s, buf);
}

/* ── A terminal write failure must not strand a graceful close ──────────────────────────────
 * Once the write side has failed terminally, queued-but-undelivered bytes can never go out, so they
 * cannot hold a graceful close open. on_close still fires EXACTLY ONCE, and still only after every
 * physically outstanding operation (a posted recv, an in-flight send) has retired. */

UTEST(stream_close, completion_write_failure_with_queue_behind_detaches) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, /*copying=*/0), 0);  /* referencing */
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "AAAA", 4), KL_STREAM_ACCEPTED);   /* batch1 in flight */
    ASSERT_EQ((int)kl_stream_write(&s, "BBBB", 4), KL_STREAM_ACCEPTED);   /* batch2 queued behind */
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(l.closed, 0);                            /* the send is still physically out */
    ASSERT_EQ(kl_stream_on_write_complete(&s, 0), -1); /* batch1 FAILS: the write side is dead */
    ASSERT_EQ(l.submit_calls, 1);                      /* batch2 is never attempted */
    ASSERT_EQ(l.closed, 1);                            /* undeliverable queue no longer blocks */
    ASSERT_EQ(kl_stream_is_detached(&s), 1);
    mk_free(&s, buf);
}

UTEST(stream_close, completion_copying_write_failure_with_queue_behind_detaches) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, /*copying=*/1), 0);  /* backend copied batch1 */
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "AAAA", 4), KL_STREAM_ACCEPTED);
    ASSERT_EQ((int)kl_stream_write(&s, "BBBB", 4), KL_STREAM_ACCEPTED);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(kl_stream_on_write_complete(&s, 0), -1);
    ASSERT_EQ(l.closed, 1);
    mk_free(&s, buf);
}

UTEST(stream_close, completion_write_failure_before_close_detaches_on_begin) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "AAAA", 4), KL_STREAM_ACCEPTED);
    ASSERT_EQ((int)kl_stream_write(&s, "BBBB", 4), KL_STREAM_ACCEPTED);
    ASSERT_EQ(kl_stream_on_write_complete(&s, 0), -1); /* fails while still OPEN */
    ASSERT_EQ((int)kl_stream_write(&s, "C", 1), KL_STREAM_ERROR);   /* sticky, as before */
    ASSERT_EQ(l.closed, 0);                            /* nobody asked to close yet */
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(l.closed, 1);                            /* nothing retirable is left: detach now */
    mk_free(&s, buf);
}

UTEST(stream_close, readiness_flush_failure_with_queue_detaches) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_writer(&s, lc_write, &l), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    l.wblock = 1;                                      /* bytes buffered */
    ASSERT_EQ((int)kl_stream_write(&s, "queued", 6), KL_STREAM_ACCEPTED);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(l.closed, 0);                            /* graceful: waiting to drain */
    l.wblock = 0; l.wfail = 1;                         /* the peer is gone: the writer fails */
    ASSERT_EQ(kl_stream_flush(&s), -1);
    ASSERT_EQ(l.closed, 1);                            /* delivery impossible → close progresses */
    ASSERT_EQ(kl_stream_flush(&s), -1);                /* later flushes stay failed ... */
    ASSERT_EQ(l.closed, 1);                            /* ... and never re-fire on_close */
    mk_free(&s, buf);
}

UTEST(stream_close, readiness_inline_write_failure_then_close_detaches) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_writer(&s, lc_write, &l), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    l.wblock = 1;
    ASSERT_EQ((int)kl_stream_write(&s, "first", 5), KL_STREAM_ACCEPTED);   /* buffered */
    l.wblock = 0; l.wfail = 1;
    ASSERT_EQ(kl_stream_flush(&s), -1);                /* fails while OPEN */
    ASSERT_EQ((int)kl_stream_write(&s, "x", 1), KL_STREAM_ERROR);   /* now sticky in readiness too */
    ASSERT_EQ(l.closed, 0);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(l.closed, 1);
    mk_free(&s, buf);
}

UTEST(stream_close, write_failure_still_waits_for_posted_recv) {
    /* The failure releases the QUEUE, not physical retirement: a posted recv still holds close. */
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, /*completion=*/1, lc_deliver, lc_arm, NULL, &l), 0);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);            /* recv posted */
    ASSERT_EQ((int)kl_stream_write(&s, "AAAA", 4), KL_STREAM_ACCEPTED);
    ASSERT_EQ((int)kl_stream_write(&s, "BBBB", 4), KL_STREAM_ACCEPTED);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(kl_stream_on_write_complete(&s, 0), -1);
    ASSERT_EQ(l.closed, 0);                            /* the recv is still physically out */
    kl_stream_on_recv(&s, 0, 0);                       /* it retires */
    ASSERT_EQ(l.closed, 1);                            /* exactly once, only now */
    mk_free(&s, buf);
}

UTEST(stream_close, healthy_graceful_close_still_drains) {
    /* The correction must not weaken the normal case: no failure, so the queue is still drained. */
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_writer(&s, lc_write, &l), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    l.wblock = 1;
    ASSERT_EQ((int)kl_stream_write(&s, "queued", 6), KL_STREAM_ACCEPTED);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(kl_stream_flush(&s), 1);                 /* would-block: still pending */
    ASSERT_EQ(l.closed, 0);                            /* NOT detached: delivery still possible */
    l.wblock = 0;
    ASSERT_EQ(kl_stream_flush(&s), 0);
    ASSERT_EQ(l.wsent, (size_t)6);                     /* every byte went out first */
    ASSERT_EQ(l.closed, 1);
    mk_free(&s, buf);
}

UTEST(stream_close, closing_refuses_new_writes) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "x", 1), KL_STREAM_ACCEPTED);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "y", 1), KL_STREAM_CLOSED);   /* new write refused while closing */
    ASSERT_EQ(l.submit_calls, 1);                              /* the refused write never submitted */
    ASSERT_EQ(kl_stream_on_write_complete(&s, 1), 0);          /* retire in-flight "x" so the write
                                                                * queue frees (write_free refuses
                                                                * while a send is in flight) */
    mk_free(&s, buf);
}

UTEST(stream_close, abortive_sync_cancel_detaches_exactly_once) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, 1, lc_deliver, lc_arm, lc_disarm, &l), 0);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, lc_cancel_recv, lc_cancel_send), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);
    l.cancel_recv_sync = 1; l.cancel_send_sync = 1;   /* both cancels retire their op inline */

    ASSERT_EQ(kl_stream_cancel(&s), 0);
    ASSERT_EQ(l.cancel_recv_calls, 1);
    ASSERT_EQ(l.cancel_send_calls, 1);
    ASSERT_EQ(l.closed_at_cancel, 0);                 /* NOT detached mid-cancel (deferred) */
    ASSERT_EQ(l.closed, 1);                           /* detached exactly once after unwind */
    ASSERT_EQ(kl_stream_is_detached(&s), 1);
    mk_free(&s, buf);
}

UTEST(stream_close, abortive_async_cancel_detaches_on_later_completions) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, 1, lc_deliver, lc_arm, lc_disarm, &l), 0);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, lc_cancel_recv, lc_cancel_send), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);
    /* async cancels: hooks just request, ops complete later */

    ASSERT_EQ(kl_stream_cancel(&s), 0);
    ASSERT_EQ(l.cancel_recv_calls, 1);
    ASSERT_EQ(l.cancel_send_calls, 1);
    ASSERT_EQ(l.closed, 0);                           /* ops still physically outstanding */

    kl_stream_on_recv(&s, 0, 0);                      /* cancelled recv completes */
    ASSERT_EQ(l.closed, 0);                           /* send still outstanding */
    ASSERT_EQ(kl_stream_on_write_complete(&s, 0), -1);/* cancelled send completes (failure) */
    ASSERT_EQ(l.closed, 1);                           /* both retired → detached */
    mk_free(&s, buf);
}

UTEST(stream_close, abortive_does_not_wait_for_queued_bytes) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, NULL, lc_cancel_send), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "AAAA", 4), KL_STREAM_ACCEPTED);   /* batch1 in flight */
    ASSERT_EQ((int)kl_stream_write(&s, "BBBB", 4), KL_STREAM_ACCEPTED);   /* batch2 queued, unsubmitted */
    l.cancel_send_sync = 1;

    ASSERT_EQ(kl_stream_cancel(&s), 0);              /* abortive: cancels in-flight send inline */
    ASSERT_EQ(l.cancel_send_calls, 1);
    ASSERT_EQ(l.closed, 1);                          /* detaches without draining batch2 */
    ASSERT_GT((int)kl_stream_write_pending(&s), 0);  /* queued bytes remain (owner frees them) */
    mk_free(&s, buf);
}

/* The cancel can lose the race: the in-flight send completes successfully after kl_stream_cancel.
 * An abortive close drops the queue, so nothing more may be submitted; a new send would carry no
 * cancel and, with a peer that has stopped reading, never complete, leaving the stream undetached. */
UTEST(stream_close, abortive_send_completing_ok_submits_nothing_more) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, NULL, lc_cancel_send), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "AAAA", 4), KL_STREAM_ACCEPTED);   /* batch1 in flight */
    ASSERT_EQ((int)kl_stream_write(&s, "BBBB", 4), KL_STREAM_ACCEPTED);   /* batch2 queued */
    ASSERT_EQ(l.submit_calls, 1);

    ASSERT_EQ(kl_stream_cancel(&s), 0);              /* cancel requested; the op completes later */
    ASSERT_EQ(l.cancel_send_calls, 1);
    ASSERT_EQ(l.closed, 0);

    (void)kl_stream_on_write_complete(&s, 1);        /* batch1 was delivered before the cancel */
    ASSERT_EQ(l.submit_calls, 1);                    /* batch2 is not sent */
    ASSERT_EQ(l.closed, 1);                          /* nothing outstanding: detached */
    mk_free(&s, buf);
}

UTEST(stream_close, abortive_no_inflight_skips_cancel_hooks) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, lc_cancel_recv, lc_cancel_send), 0);
    ASSERT_EQ(kl_stream_cancel(&s), 0);              /* nothing outstanding */
    ASSERT_EQ(l.cancel_recv_calls, 0);              /* hooks only called when an op is in flight */
    ASSERT_EQ(l.cancel_send_calls, 0);
    ASSERT_EQ(l.closed, 1);
    mk_free(&s, buf);
}

UTEST(stream_close, graceful_then_cancel_escalation) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, NULL, lc_cancel_send), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);

    ASSERT_EQ(kl_stream_close_begin(&s), 0);         /* graceful: waits on the send */
    ASSERT_EQ(l.closed, 0);
    ASSERT_EQ(l.cancel_send_calls, 0);               /* graceful does not cancel */

    l.cancel_send_sync = 1;
    ASSERT_EQ(kl_stream_cancel(&s), 0);              /* escalate to abortive */
    ASSERT_EQ(l.cancel_send_calls, 1);               /* now the send is cancelled */
    ASSERT_EQ(l.closed, 1);                          /* detached once */
    mk_free(&s, buf);
}

UTEST(stream_close, idempotent_double_begin_and_after_closed) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(l.closed, 1);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);         /* already CLOSED: no-op */
    ASSERT_EQ(kl_stream_cancel(&s), 0);              /* also no-op after CLOSED */
    ASSERT_EQ(l.closed, 1);                          /* on_close fired exactly once */
    mk_free(&s, buf);
}

UTEST(stream_close, double_begin_while_waiting_fires_once) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);         /* second begin while CLOSING: no-op */
    ASSERT_EQ(l.closed, 0);
    ASSERT_EQ(kl_stream_on_write_complete(&s, 1), 0);
    ASSERT_EQ(l.closed, 1);                          /* still exactly once */
    mk_free(&s, buf);
}

UTEST(stream_close, abortive_repeat_cancel_requests_once_per_op) {
    /* Two kl_stream_cancel() calls while BOTH ops remain outstanding → one invocation per hook. */
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, 1, lc_deliver, lc_arm, lc_disarm, &l), 0);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, lc_cancel_recv, lc_cancel_send), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);
    /* async cancels: hooks only request, ops stay outstanding */

    ASSERT_EQ(kl_stream_cancel(&s), 0);
    ASSERT_EQ(l.cancel_recv_calls, 1);
    ASSERT_EQ(l.cancel_send_calls, 1);
    ASSERT_EQ(kl_stream_cancel(&s), 0);              /* both ops still outstanding: no re-request */
    ASSERT_EQ(l.cancel_recv_calls, 1);
    ASSERT_EQ(l.cancel_send_calls, 1);
    ASSERT_EQ(l.closed, 0);

    kl_stream_on_recv(&s, 0, 0);
    ASSERT_EQ(kl_stream_on_write_complete(&s, 0), -1);
    ASSERT_EQ(l.closed, 1);                          /* detached once both retired */
    mk_free(&s, buf);
}

UTEST(stream_close, recv_retires_between_cancels_send_not_repeated) {
    /* Receive retires between the two cancel calls → send cancellation still isn't repeated. */
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_read_init(&s, 1, lc_deliver, lc_arm, lc_disarm, &l), 0);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, lc_cancel_recv, lc_cancel_send), 0);
    ASSERT_EQ(kl_stream_read_start(&s), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);

    ASSERT_EQ(kl_stream_cancel(&s), 0);
    ASSERT_EQ(l.cancel_recv_calls, 1);
    ASSERT_EQ(l.cancel_send_calls, 1);

    kl_stream_on_recv(&s, 0, 0);                     /* recv retires between the two cancels */
    ASSERT_EQ(l.closed, 0);                          /* send still outstanding */

    ASSERT_EQ(kl_stream_cancel(&s), 0);             /* recv gone; send already requested */
    ASSERT_EQ(l.cancel_recv_calls, 1);              /* not re-requested (op already retired) */
    ASSERT_EQ(l.cancel_send_calls, 1);              /* not repeated (same op still outstanding) */

    ASSERT_EQ(kl_stream_on_write_complete(&s, 0), -1);
    ASSERT_EQ(l.closed, 1);
    mk_free(&s, buf);
}

UTEST(stream_close, sync_cancel_then_reentrant_cancel_fires_once) {
    /* A cancel hook that synchronously retires its op AND reentrantly calls kl_stream_cancel: the
     * depth counter keeps finalization deferred until the outermost frame unwinds → on_close once,
     * never mid-cancel, and no duplicate cancel request. */
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, NULL, lc_cancel_send), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);
    l.cancel_send_sync = 1; l.cancel_send_reentrant = 1;

    ASSERT_EQ(kl_stream_cancel(&s), 0);
    ASSERT_EQ(l.cancel_send_calls, 1);              /* reentrant call did NOT re-invoke the hook */
    ASSERT_EQ(l.closed_at_cancel, 0);              /* not detached mid-cancel (deferred by depth) */
    ASSERT_EQ(l.closed, 1);                        /* detached exactly once after unwind */
    mk_free(&s, buf);
}

UTEST(stream_close, escalation_then_repeat_abortive_no_repeat) {
    /* Graceful → abortive escalation, then ANOTHER abortive call → cancel issued exactly once. */
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, NULL, lc_cancel_send), 0);
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);

    ASSERT_EQ(kl_stream_close_begin(&s), 0);        /* graceful: no cancel */
    ASSERT_EQ(l.cancel_send_calls, 0);
    ASSERT_EQ(kl_stream_cancel(&s), 0);             /* escalate → cancel once */
    ASSERT_EQ(l.cancel_send_calls, 1);
    ASSERT_EQ(kl_stream_cancel(&s), 0);             /* repeat abortive → no re-request */
    ASSERT_EQ(l.cancel_send_calls, 1);
    ASSERT_EQ(l.closed, 0);

    ASSERT_EQ(kl_stream_on_write_complete(&s, 0), -1);
    ASSERT_EQ(l.closed, 1);
    mk_free(&s, buf);
}

UTEST(stream_close, set_cancel_frozen_once_closing) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_set_submit(&s, lc_submit, &l, 0), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_set_cancel(&s, NULL, lc_cancel_send), 0);   /* OK while OPEN */
    ASSERT_EQ((int)kl_stream_write(&s, "z", 1), KL_STREAM_ACCEPTED);
    ASSERT_EQ(kl_stream_close_begin(&s), 0);                        /* now CLOSING */
    ASSERT_EQ(kl_stream_set_cancel(&s, lc_cancel_recv, lc_cancel_send), -1); /* frozen */
    ASSERT_EQ(kl_stream_on_write_complete(&s, 1), 0);          /* retire in-flight "z" so the write
                                                                * queue frees (not in flight) */
    mk_free(&s, buf);
}

UTEST(stream_close, init_rejects_double_and_null) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);
    ASSERT_EQ(kl_stream_close_init(&s, NULL, &l), -1);       /* on_close required */
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), 0);
    ASSERT_EQ(kl_stream_close_init(&s, lc_on_close, &l), -1);/* double init rejected */
    ASSERT_EQ(kl_stream_set_cancel(&s, lc_cancel_recv, lc_cancel_send), 0);
    mk_free(&s, buf);
}

UTEST(stream_close, uninited_lifecycle_is_safe) {
    KlStream s; char *buf; LC l; mk(&s, &buf, &l);   /* no close_init */
    ASSERT_EQ(kl_stream_close_begin(&s), -1);
    ASSERT_EQ(kl_stream_cancel(&s), -1);
    ASSERT_EQ(kl_stream_set_cancel(&s, NULL, NULL), -1);
    ASSERT_EQ(kl_stream_close_state(&s), KL_STREAM_STATE_OPEN);
    ASSERT_EQ(kl_stream_is_detached(&s), 0);
    mk_free(&s, buf);
}

/* ── Closing from the read callback: on_close may free the stream ──────────────────────────────
 * The owner frees the stream in on_close (legal: reuse/free after detachment). The stream lives in
 * its own page-aligned region and on_close revokes all access to it (PROT_NONE / PAGE_NOACCESS), so
 * any touch of the stream after on_close faults in every build, sanitizers or not. A second variant
 * frees a heap stream through the default allocator (a use-after-free that ASan reports). The record
 * of what happened lives outside the stream. */
typedef struct {
    int deliver_calls;
    int in_deliver_cb;     /* 1 while the deliver callback runs */
    int closed;            /* on_close count */
    int closed_in_cb;      /* on_close fired while the deliver callback was still running */
    int arm_calls, disarm_calls;
    int writable_calls;
    int in_writable_cb;    /* 1 while the writable callback runs */
    int closed_in_wcb;     /* on_close fired while the writable callback was still running */
} RcLog;

enum {
    RC_CLOSE_BEGIN = 0,      /* kl_stream_close_begin */
    RC_CANCEL = 1,           /* kl_stream_cancel */
    RC_WRITABLE_CANCEL = 2,  /* block a write, flush: the writable callback cancels (readiness) */
    RC_REARM_SEND_CANCEL = 3 /* re-arm, post a send, cancel: both cancel hooks retire inline */
};
enum { RC_GUARD = 0, RC_HEAP = 1 };

typedef struct {
    KlStream s;
    char     buf[64];
    RcLog   *log;
    int      action;       /* RC_CLOSE_BEGIN / RC_CANCEL from the deliver callback */
    int      release;      /* RC_GUARD (revoke access) / RC_HEAP (free) in on_close */
    int      sync_arm;     /* the next arm completes inline with 3 bytes */
    int      wblock;       /* readiness writer: 1 = would-block */
    size_t   region;       /* RC_GUARD: mapped size */
    KlAllocator alloc;     /* RC_HEAP: the allocator that owns this holder */
} RcHolder;

static size_t rc_page(void) {
#ifdef _WIN32
    SYSTEM_INFO si; GetSystemInfo(&si); return (size_t)si.dwPageSize;
#else
    long p = sysconf(_SC_PAGESIZE); return p > 0 ? (size_t)p : 4096;
#endif
}

static RcHolder *rc_new(RcLog *log, int release) {
    RcHolder *h = NULL;
    memset(log, 0, sizeof(*log));
    if (release == RC_GUARD) {
        size_t pg = rc_page();
        size_t sz = (sizeof(RcHolder) + pg - 1) / pg * pg;
#ifdef _WIN32
        h = VirtualAlloc(NULL, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
        void *m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        h = (m == MAP_FAILED) ? NULL : m;
#endif
        if (!h) return NULL;
        memset(h, 0, sizeof(*h));
        h->region = sz;
    } else {
        KlAllocator a = kl_allocator_default();
        h = a.malloc(a.ctx, sizeof(*h));
        if (!h) return NULL;
        memset(h, 0, sizeof(*h));
        h->alloc = a;
    }
    h->log = log;
    h->release = release;
    h->s.read_buf = h->buf;
    h->s.read_cap = sizeof(h->buf);
    return h;
}

/* After on_close revoked access: restore it and unmap (the test, not the stream, owns the region). */
static void rc_unmap(RcHolder *h, size_t sz) {
#ifdef _WIN32
    (void)sz;
    VirtualFree(h, 0, MEM_RELEASE);
#else
    munmap(h, sz);
#endif
}

static void rc_on_close(void *ctx) {
    RcHolder *h = ctx;
    RcLog *log = h->log;
    log->closed++;
    if (log->in_deliver_cb) log->closed_in_cb = 1;
    if (log->in_writable_cb) log->closed_in_wcb = 1;
    if (h->s.wq_inited && !h->s.send_inflight) kl_stream_write_free(&h->s);   /* owner's release */
    if (h->release == RC_GUARD) {
#ifdef _WIN32
        DWORD old; VirtualProtect(h, h->region, PAGE_NOACCESS, &old);
#else
        mprotect(h, h->region, PROT_NONE);
#endif
    } else {
        KlAllocator a = h->alloc;
        a.free(a.ctx, h, sizeof(*h));
    }
}

static void rc_writable(void *ctx) {
    RcHolder *h = ctx;
    RcLog *log = h->log;
    log->writable_calls++;
    log->in_writable_cb = 1;
    kl_stream_cancel(&h->s);
    log->in_writable_cb = 0;
}

static kl_ssize_t rc_write(const char *d, size_t n, void *ctx) {
    (void)d; RcHolder *h = ctx; return h->wblock ? 0 : (kl_ssize_t)n;
}
static int rc_submit(void *ctx, const char *d, size_t n) { (void)ctx; (void)d; (void)n; return 0; }
static int rc_cancel_recv(void *ctx) { RcHolder *h = ctx; kl_stream_on_recv(&h->s, 0, 0); return 0; }
static int rc_cancel_send(void *ctx) { RcHolder *h = ctx; kl_stream_on_write_complete(&h->s, 0); return 0; }

static void rc_deliver(void *ctx, const char *b, size_t n, int ok) {
    (void)b; (void)n; (void)ok;
    RcHolder *h = ctx;
    RcLog *log = h->log;
    log->deliver_calls++;
    log->in_deliver_cb = 1;
    switch (h->action) {
    case RC_CANCEL:
        kl_stream_cancel(&h->s);
        break;
    case RC_WRITABLE_CANCEL: {
        char x[16] = {0};
        h->wblock = 1;
        kl_stream_write(&h->s, x, sizeof(x));         /* buffered: fills the queue */
        kl_stream_write(&h->s, x, 1);                 /* WOULD_BLOCK: arms the writable edge */
        kl_stream_on_writable(&h->s, rc_writable, h);
        h->wblock = 0;
        kl_stream_flush(&h->s);                       /* edge fires; its cancel is deferred */
        break;
    }
    case RC_REARM_SEND_CANCEL: {
        char x[8] = {0};
        kl_stream_read_start(&h->s);                  /* a receive is outstanding again */
        kl_stream_write(&h->s, x, sizeof(x));         /* a send is in flight */
        kl_stream_cancel(&h->s);                      /* both hooks retire their op inline */
        break;
    }
    default:
        kl_stream_close_begin(&h->s);
        break;
    }
    log->in_deliver_cb = 0;   /* the holder may be gone by now: touch only the log */
}

static int rc_arm(void *ctx) {
    RcHolder *h = ctx;
    h->log->arm_calls++;
    if (h->sync_arm) {                                /* provider completes inside the arm */
        h->sync_arm = 0;
        memcpy(h->buf, "abc", 3);
        kl_stream_on_recv(&h->s, 3, 1);               /* the stream may be detached after this */
    }
    return 0;
}
static void rc_disarm(void *ctx) { RcHolder *h = ctx; h->log->disarm_calls++; }

static int rc_setup(RcHolder *h, int completion, int action) {
    h->action = action;
    if (kl_stream_read_init(&h->s, completion, rc_deliver, rc_arm, rc_disarm, h) != 0) return -1;
    if (action == RC_WRITABLE_CANCEL) {               /* readiness writer, 16-byte queue */
        g_alloc = kl_allocator_default();
        if (kl_stream_write_init(&h->s, &g_alloc, 16) != 0) return -1;
        if (kl_stream_set_writer(&h->s, rc_write, h) != 0) return -1;
    } else if (action == RC_REARM_SEND_CANCEL) {      /* completion submit + inline cancel hooks */
        g_alloc = kl_allocator_default();
        if (kl_stream_write_init(&h->s, &g_alloc, 64) != 0) return -1;
        if (kl_stream_set_submit(&h->s, rc_submit, h, 0) != 0) return -1;
    }
    if (kl_stream_close_init(&h->s, rc_on_close, h) != 0) return -1;
    if (action == RC_REARM_SEND_CANCEL)
        return kl_stream_set_cancel(&h->s, rc_cancel_recv, rc_cancel_send);
    return 0;
}

/* Paths into the deliver callback. */
enum {
    RC_RECV_DATA,     /* async receive completes with data */
    RC_RECV_EOF,      /* async receive completes terminally */
    RC_RESUME_HELD,   /* completion mode: a receive held while paused, delivered by resume */
    RC_START_SYNC,    /* read_start's arm completes inline (nested delivery) */
    RC_RESUME_SYNC    /* resume's re-arm completes inline (nested delivery) */
};

/* Drive one path; the stream is detached (and unusable) once the entry point returns. Returns the
 * entry point's result, or -2 if the setup itself failed. */
static int rc_run(RcHolder *h, int completion, int action, int path) {
    if (rc_setup(h, completion, action) != 0) return -2;
    switch (path) {
    case RC_RECV_DATA:
        if (kl_stream_read_start(&h->s) != 0) return -2;
        memcpy(h->buf, "abc", 3);
        return kl_stream_on_recv(&h->s, 3, 1);
    case RC_RECV_EOF:
        if (kl_stream_read_start(&h->s) != 0) return -2;
        return kl_stream_on_recv(&h->s, 0, 0);
    case RC_RESUME_HELD:
        if (kl_stream_read_start(&h->s) != 0) return -2;
        kl_stream_pause(&h->s);
        if (kl_stream_on_recv(&h->s, 3, 1) != 0) return -2;   /* held, not delivered */
        if (!kl_stream_read_held(&h->s) || h->log->deliver_calls != 0) return -2;
        return kl_stream_resume(&h->s);
    case RC_START_SYNC:
        h->sync_arm = 1;
        return kl_stream_read_start(&h->s);
    case RC_RESUME_SYNC:
        kl_stream_pause(&h->s);                       /* paused before start: nothing armed */
        h->sync_arm = 1;
        return kl_stream_resume(&h->s);
    default:
        return -2;
    }
}

static int rc_case(int completion, int action, int path, int release, RcLog *log) {
    RcHolder *h = rc_new(log, release);
    if (!h) return -3;
    size_t sz = h->region;
    int rc = rc_run(h, completion, action, path);
    if (log->closed == 0) {                           /* not detached: still the test's to release */
        if (release == RC_GUARD) rc_unmap(h, sz);
        else { KlAllocator a = h->alloc; a.free(a.ctx, h, sizeof(*h)); }
        return rc == 0 ? -4 : rc;
    }
    if (release == RC_GUARD) rc_unmap(h, sz);
    return rc;
}

#define RC_EXPECT(completion, action, path, release)                                         \
    do {                                                                                     \
        RcLog log_;                                                                          \
        ASSERT_EQ(rc_case((completion), (action), (path), (release), &log_), 0);             \
        ASSERT_EQ(log_.deliver_calls, 1);                                                    \
        ASSERT_EQ(log_.closed, 1);           /* detached exactly once */                     \
        ASSERT_EQ(log_.closed_in_cb, 0);     /* ...after the deliver callback returned */    \
    } while (0)

UTEST(stream_close, deliver_close_begin_on_close_frees_completion) {
    RC_EXPECT(1, RC_CLOSE_BEGIN, RC_RECV_DATA, RC_GUARD);
    RC_EXPECT(1, RC_CLOSE_BEGIN, RC_RECV_EOF,  RC_GUARD);
    RC_EXPECT(1, RC_CLOSE_BEGIN, RC_RECV_DATA, RC_HEAP);
}

UTEST(stream_close, deliver_close_begin_on_close_frees_readiness) {
    RC_EXPECT(0, RC_CLOSE_BEGIN, RC_RECV_DATA, RC_GUARD);
    RC_EXPECT(0, RC_CLOSE_BEGIN, RC_RECV_EOF,  RC_GUARD);
    RC_EXPECT(0, RC_CLOSE_BEGIN, RC_RECV_DATA, RC_HEAP);
}

UTEST(stream_close, deliver_cancel_on_close_frees_completion) {
    RC_EXPECT(1, RC_CANCEL, RC_RECV_DATA, RC_GUARD);
    RC_EXPECT(1, RC_CANCEL, RC_RECV_EOF,  RC_GUARD);
    RC_EXPECT(1, RC_CANCEL, RC_RECV_DATA, RC_HEAP);
}

UTEST(stream_close, deliver_cancel_on_close_frees_readiness) {
    RC_EXPECT(0, RC_CANCEL, RC_RECV_DATA, RC_GUARD);
    RC_EXPECT(0, RC_CANCEL, RC_RECV_EOF,  RC_GUARD);
    RC_EXPECT(0, RC_CANCEL, RC_RECV_DATA, RC_HEAP);
}

UTEST(stream_close, resume_held_deliver_closes_on_close_frees) {
    RC_EXPECT(1, RC_CLOSE_BEGIN, RC_RESUME_HELD, RC_GUARD);
    RC_EXPECT(1, RC_CANCEL,      RC_RESUME_HELD, RC_GUARD);
    RC_EXPECT(1, RC_CLOSE_BEGIN, RC_RESUME_HELD, RC_HEAP);
}

UTEST(stream_close, inline_arm_deliver_closes_on_close_frees) {
    for (int completion = 0; completion <= 1; completion++) {
        RC_EXPECT(completion, RC_CLOSE_BEGIN, RC_START_SYNC,  RC_GUARD);
        RC_EXPECT(completion, RC_CANCEL,      RC_START_SYNC,  RC_GUARD);
        RC_EXPECT(completion, RC_CLOSE_BEGIN, RC_RESUME_SYNC, RC_GUARD);
        RC_EXPECT(completion, RC_CANCEL,      RC_RESUME_SYNC, RC_GUARD);
        RC_EXPECT(completion, RC_CLOSE_BEGIN, RC_START_SYNC,  RC_HEAP);
    }
}

UTEST(stream_close, deliver_flush_writable_cancel_on_close_frees) {
    RcLog log;
    ASSERT_EQ(rc_case(0, RC_WRITABLE_CANCEL, RC_RECV_DATA, RC_GUARD, &log), 0);
    ASSERT_EQ(log.deliver_calls, 1);
    ASSERT_EQ(log.writable_calls, 1);                /* the edge fired inside the delivery */
    ASSERT_EQ(log.closed, 1);
    ASSERT_EQ(log.closed_in_cb, 0);                  /* after the deliver callback returned */
    ASSERT_EQ(log.closed_in_wcb, 0);                 /* ...and after the writable callback */
}

UTEST(stream_close, deliver_rearm_send_inline_cancels_on_close_frees) {
    RcLog log;
    ASSERT_EQ(rc_case(1, RC_REARM_SEND_CANCEL, RC_RECV_DATA, RC_GUARD, &log), 0);
    ASSERT_EQ(log.deliver_calls, 1);                 /* the cancelled re-arm delivers nothing */
    ASSERT_EQ(log.closed, 1);
    ASSERT_EQ(log.closed_in_cb, 0);
}

UTEST_MAIN();
