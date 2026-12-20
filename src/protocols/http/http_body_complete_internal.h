/*
 * http_body_complete_internal.h: INTERNAL. Where a request parser reports that a body's framing has
 * ended, so the connection layer decides when the reader's on_complete runs.
 */
#ifndef KEEL_SRC_HTTP_BODY_COMPLETE_INTERNAL_H
#define KEEL_SRC_HTTP_BODY_COMPLETE_INTERNAL_H

#include <keel/http_request.h>

/* The request's body framing has ended (the built-in llhttp backend's message-complete). The reader
 * (req->body_reader, non-NULL) gets on_complete now, unless a reader callback has stopped body
 * delivery (it suspended the connection, selected an answer, or paused the read): then the
 * completion is owed and delivered once, after any kept body bytes, by the resume that awaits the
 * body or the un-pause. A request with no connection (a parser driven directly) gets it now. */
void kl_internal_http_request_body_complete(KlHttpRequest *req);

#endif /* KEEL_SRC_HTTP_BODY_COMPLETE_INTERNAL_H */
