/*
 * drain_internal.h - INTERNAL. A KlDrain write that also reports how much of its input it took.
 */
#ifndef KEEL_SRC_DRAIN_INTERNAL_H
#define KEEL_SRC_DRAIN_INTERNAL_H

#include <keel/drain.h>

/* kl_drain_write(), with *taken (never NULL) set to how many bytes of `data` left the caller's
 * hands: written by the writer or kept in the buffer. On 0 it is `len`. On -1 it is what the
 * writer wrote before the failure (a direct write that went out in part, then the remainder could
 * not be buffered: the bound or an allocation), else 0; a writer that claims more than it was
 * given counts as having taken all of it. A caller that has to know whether a write it gives up on
 * already reached the writer (a response head: http_response.c) reads it. */
int kl_internal_drain_write_taken(KlDrain *d, const char *data, size_t len, size_t *taken);

#endif /* KEEL_SRC_DRAIN_INTERNAL_H */
