----------------------------- MODULE Http1Reuse -----------------------------
\* Request identity on one kept-alive HTTP/1.1 server connection: from a request's head to its
\* terminal, and the single transition that makes the connection eligible for the next request.
\*
\* Models:
\*   src/protocols/http/http_connection.c: kl_internal_http_conn_release kl_internal_http_conn_tls_failed kl_internal_http_conn_res_tls_failed conn_dispatch_request_body conn_invoke_streaming_handler conn_process conn_run_post_middleware_and_handle conn_ingest_body kl_internal_http_conn_resume_body kl_internal_http_conn_parse_headers kl_internal_http_conn_on_readable kl_internal_http_conn_on_writable conn_send_complete conn_keepalive_reset conn_end_keepalive conn_note_overrun conn_body_framing_complete kl_internal_http_conn_begin_drain kl_internal_http_conn_reject_final kl_internal_http_conn_tls_body_pending conn_stream_given_up conn_stream_handed_over kl_internal_http_conn_stray_input request_body_complete request_body_received request_overrun body_kept dispatch_depth conn_body_feed_stop conn_keep_body conn_body_complete conn_deliver_owed kl_internal_http_request_body_complete body_complete_owed conn_log_access conn_finished_outcome conn_response_transmitted kl_internal_http_conn_log_ended conn_init_response access_logged
\*   src/protocols/http/http_conn_internal.h: access_logged kl_internal_http_conn_log_ended kl_internal_http_conn_tls_failed tls_shutdown_sent tls_shutdown_abandoned kl_http_conn_body_done kl_http_conn_body_read_stopped kl_http_conn_in_driving_frame request_body_complete request_body_received request_overrun body_kept comp_recv_posted comp_ops comp_tlsq_resp_pending async_op async_gen dispatch_depth reject_discard comp_gen body_complete_owed
\*   src/protocols/http/completion_http_server.c: comp_on_read comp_on_write comp_tls_on_write comp_after_state comp_after_send_complete comp_drive_reading comp_try_reading comp_drive_body comp_start_body_read comp_tls_drive comp_tls_drive_once comp_tls_send_stream kl_internal_comp_post_recv kl_internal_http_comp_resume kl_internal_http_comp_post_read kl_internal_http_comp_carry_drive kl_internal_http_comp_quiesce_accepts comp_drain_receive comp_drive_head kl_internal_http_comp_owns_output
\*   src/protocols/http/async.c: kl_async_suspend kl_async_complete async_lookup async_retire async_cancel_close kl_internal_async_cancel_all kl_internal_async_sweep_deadlines kl_internal_async_drive_readiness
\*   src/protocols/http/http_server_core.c: request_handling_conn kl_http_request_await_body kl_http_request_send_response kl_http_request_pause_body kl_http_request_resume_body kl_internal_http_server_sweep_conn_timeouts kl_http_server_free kl_internal_http_server_conn_release kl_internal_http_server_run_completion_loop kl_internal_http_server_carry kl_internal_http_conn_carry_mark kl_internal_http_conn_carry_mark_held kl_internal_http_conn_carry_drivable
\*   src/protocols/http/http_server.c: server_run server_conn_transition server_carry_drive kl_internal_http_conn_on_readable kl_internal_http_conn_on_writable
\*   src/protocols/http/http_response.c: kl_http_response_reset kl_http_response_begin_stream kl_http_response_end_stream kl_internal_http_response_stream_open stream_ended kl_http_response_committed head_committed kl_internal_http_response_build_iovec kl_internal_http_response_send_driven kl_http_response_status kl_http_response_header kl_http_response_file kl_http_response_free kl_http_response_init kl_http_response_send res_has_wire headers_sent res_send_failed stream_error
\*   include/keel/http_response.h: kl_http_response_committed head_committed
\*   src/protocols/http/http1_chunked.c: kl_internal_http1_chunked_decode_used KL_HTTP1_CHUNK_DONE KL_HTTP1_CHUNKED_STOPPED
\*   src/protocols/http/http1_parser_llhttp.c: on_headers_complete on_message_complete llhttp_parse kl_internal_http_request_body_complete
\*   include/keel/http_request.h: kl_http_request_conn _server_ctx keep_alive kl_http_request_end_keepalive
\*   src/protocols/websocket/http_server_ws.c: kl_internal_ws_server_upgrade keepalive_ended
\* End of models.
\*
\* The input stream is fixed at the start: for each message a head unit, then its body units. The
\* units are used strictly in order, so a position says where each one is: `cur` are used (by a parser,
\* or discarded), then `raw` + `kept` sit unparsed in read_buf (`kept` is the code's body_kept; `raw` is
\* what the code no longer accounts for), then `eng` sit in the TLS engine, the rest is on the wire.
\* The request in progress is (gen, cm): gen counts the reuse transitions, cm is the message whose
\* head the server parsed; rem is what its framing still needs. Nothing in the model assumes that
\* the two agree: whether the head really came from a head unit is checked (BodyStaysBody).
\*
\* Three notions are kept apart:
\*   logical termination  - the request's one terminal (ans): SendDone, or the connection's end;
\*   reuse eligibility    - Reuse (conn_keepalive_reset), the only step that raises gen;
\*   physical retirement  - rq (posted receives), sg (a posted send), op / work (a suspension and the
\*                          tokens still held for it), each carrying the gen it was made for.
\*
\* Action map (every action is one callback of the loop thread, so it is atomic):
\*   ReadEvent = a readable event (kl_internal_http_conn_on_readable; READ is armed only in READING and an
\*     unpaused READING_BODY, http_server.c transition); RecvDone = comp_on_read; SendDoneC =
\*     comp_on_write; SendProgress = kl_internal_http_conn_on_writable (readiness); Redrive = the read of
\*     input the TLS engine already holds within the drive that reached it (comp_tls_drive_once,
\*     kl_internal_http_conn_tls_body_pending), run before the frame returns, so nothing interleaves;
\*     Carry = the carry pass's drive of a connection marked carry_due (kl_internal_http_server_carry with
\*     server_carry_drive / kl_internal_http_comp_carry_drive): a frame of its own, from the server loop.
\*     With CarryPass a kept-alive TLS connection that may hold its next request, a resume into the
\*     body with input held (kept bytes, the engine) and an out-of-frame body resume with input held
\*     are marked (carry) instead of driven in the frame that answered or resumed; FALSE, for the
\*     negative controls, reads them on in that frame (the nested drive);
\*   HeadIn = conn_dispatch_request_body; BodyIn = conn_ingest_body; Finish = conn_send_complete;
\*   Reuse = conn_keepalive_reset; EndConn = kl_internal_http_conn_begin_drain;
\*   Resume = kl_async_complete with the token of one suspension; CancelOp = a deadline, a hang-up or
\*     kl_async_cancel; ExtSend / ExtAwait / ExtSuspend / ExtResume / ExtStream = a timer, watcher or
\*     worker callback of request g calling kl_http_request_send_response, _await_body,
\*     kl_async_suspend, kl_http_request_resume_body, or a stream writer, outside any dispatch frame;
\*   End = kl_http_request_end_keepalive from a frame that drives the request (the dispatch frame: its
\*     middleware or handler, HeadIn; an op's on_resume, Resume); ExtEnd = the same call from outside
\*     any frame (a timer, watcher, done_fn, on_cancel, another connection's frame), through a request
\*     pointer; Upgraded = the WebSocket or h2c upgrade taken at the dispatch (the connection leaves
\*     HTTP/1.1 and lives on);
\*   BodyTimeout = the sweep's reject (kl_internal_http_server_sweep_conn_timeouts); BodyError = a framing or
\*     reader error (kl_internal_http_conn_reject_final, or the on_error chain's own answer or suspension);
\*   Die = peer end, idle timeout, write failure; StopRun = kl_http_server_run returned; FreeBegin ..
\*     FreeEnd = kl_internal_async_cancel_all, in which another op's on_cancel may call Resume, ExtSend, ExtResume.
\*   Release / Accept = the slot returns to the pool once nothing is posted on it (comp_ops) and the
\*     next connection is accepted into the same slot (kl_internal_http_conn_acquire).
\*
\* Identities. Request: gen (never reused). Connection: cid. Slot: the one KlHttpConn, whose req and
\* res storage every request of every connection of the slot shares; the storage carries no request
\* identity. Authority, by the path it is exercised through:
\*   request pointer   slot storage; checked: _server_ctx set, the state, and a frame that drives it
\*                     (request_handling_conn, kl_http_conn_in_driving_frame)
\*   response pointer  slot storage; checked: the stream's own state (open / not yet begun)
\*   connection ptr    the slot; checked: the state, and a frame that drives it unless the free runs
\*                     (kl_async_suspend, kl_http_conn_in_driving_frame, s->freeing)
\*   token             server, slot, async_gen; checked: that suspension is the pending one
\*   posted receive    the slot's stream; checked: comp_closing, then dispatched by the CURRENT state
\*   posted send       the slot's stream; checked: comp_closing
\* `work` is the tokens still held for a suspension, live or not; a stale one is isolated by its check.
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
  Model,         \* "R" readiness | "C" completion
  Tls,           \* the connection's transport is TLS
  MaxBody,       \* the first message's body: 0..MaxBody units
  MaxBody2,      \* the second message's: 0..MaxBody2 (0 or 1)
  MaxSus,        \* suspensions in one behaviour
  \* Caller behaviour the API accepts today. TRUE = the caller may do it.
  OutOfFrame,    \* ExtSend / ExtSuspend / ExtAwait while its own request is still in progress
  PastEnd,       \* awaits the body (or stays parked) after the framing ended, or after it answered
  ResumeInFeed,  \* pauses and resumes the body inside on_data while the dispatch feeds the leftover
  KeepsPointers, \* a callback acts through its request / response pointer after its request ended
  SlotReuse,     \* a second connection is accepted into the slot
  Teardown,      \* the run may return and the server be freed
  NestedDrive,   \* a resume awaits and un-pauses the body inside its own frame (completion over TLS)
  Drain,         \* a graceful stop may begin
  HeadReq,       \* the first request has a bodyless response (HEAD): an open stream is complete
  ParserGap,     \* the parser may report the end early (an assumption test; the code's parser: FALSE)
  \* The design. Main (the tree in model-sync.txt): Guard = {"parsed"}, Flags = TRUE, SuspendFrame, WriteFrame, D,
  \* PostOnce, Backstop, LateAwait and CarryPass TRUE, OffState = "stray", PastInput = "e2d", the rest FALSE.
  Guard,         \* candidate predicates Reuse requires besides req.keep_alive (see GuardOK)
  Flags,         \* the per-path conn_end_keepalive calls for unread or over-read input
  SuspendFrame,            \* kl_async_suspend is accepted only inside a frame of its connection, or in the free
  WriteFrame,    \* the request writers (send_response, await_body) likewise
  OffState,      \* plaintext: input landing outside READING / READING_BODY is "parse"d, "park"ed, "end"s it,
                 \* or is "stray" input (kl_internal_http_conn_stray_input: kept for an unfinished body, else an overrun)
  PastInput,     \* input after the body's end: "parse"d, or refused
                 \* ("ingest", "e2", "ingestf", "e2f", "e2d": see Refused)
  D,             \* no body receive is posted from inside a frame that drives the connection
  PostOnce,      \* the reuse posts no receive while one is posted
  Backstop,      \* the sweep releases a timed-out completion connection that has nothing posted
  HandleGen,     \* a request / response handle carries its request's generation, and is refused after it
LateAwait,     \* awaiting the body is refused outside a frame once the answer is being sent
  PlainAwait,    \* awaiting the body takes effect on a plain route too (main: FALSE, the call is refused there)
  CarryPass,     \* held input after an answer, and a resume's deferred work, go to the carry pass (main: TRUE)
  EndApi,        \* kl_http_request_end_keepalive: "off" (not called), "main" (frame-gated, upgrades
                 \* declined), "noframe" (accepted outside a frame), "nogate" (upgrades not declined)
  \* Regressions (never in a design; each makes one property fail).
  EarlyReuse,    \* completion: the answer's end is taken before its send completed
  TokenBySlot,   \* a token is accepted for whatever suspension is pending
  Commit,        \* the response commit (kl_http_response_committed): "off" (not modelled: no setter step),
                 \* "main" (a committed response refuses every setter), and one regression per property:
                 \* "nogate" (a setter ignores the commit), "release" (a refused file setter closes the
                 \* response's descriptor), "transfer" (a refused file setter takes the offered one),
                 \* "unmark" (the connection's end clears the commit), "nomark" (an application's own
                 \* kl_http_response_send writes the head without marking it committed). The "fail*"
                 \* values are "main" plus a terminal send failure (SendFail below): "failmain" (the
                 \* code), "failnosticky" (the failure is not kept: the driver resumes the response),
                 \* "failnotify" (the release ignores the connection's mark and sends close_notify on
                 \* the failed session), "failnomark" (the failed send does not mark the connection).
                 \* The "log*" values are "failmain" plus the access log (KlHttpAccessLogFn: the entry
                 \* of each committed response, its outcome, the per-request access_logged flag):
                 \* "logmain" (the code), and one regression per property: "logdouble" (the
                 \* release's last call ignores access_logged and logs again), "loguncommitted" (the
                 \* release logs a response that was never committed), "logokfail" (the release
                 \* reports a failed send COMPLETED), "logfailfinish" (the driver's finish reports a
                 \* completed response FAILED), "lognoreset" (conn_init_response does not clear
                 \* access_logged), "logskipend" (neither the release nor the free logs FAILED)
  Owe            \* the end of a body reached by the on_data that stopped delivery: "defer" (main: on_complete
                 \* owed, delivered by the resume), "now" (on_complete at once), "drop" (owed, never delivered),
                 \* "selfnomark" (as defer, but an on_data that completes its own suspension leaves the owed
                 \* on_complete without the carry mark)

ASSUME Owe \in {"defer", "now", "drop", "selfnomark"}
LogVariants == {"logmain", "logdouble", "loguncommitted", "logokfail", "logfailfinish", "lognoreset",
                "logskipend"}
ASSUME Commit \in {"off", "main", "nogate", "release", "transfer", "unmark", "nomark",
                   "failmain", "failnosticky", "failnotify", "failnomark"} \cup LogVariants
(* The terminal send failure (kl_internal_http_response_send_driven: res_send_failed): "off" unless Commit
 * names one of the fail* variants, so every other config's state space is unchanged. *)
SendFail == CASE Commit \in {"failmain"} \cup LogVariants -> "main" [] Commit = "failnosticky" -> "nosticky"
              [] Commit = "failnotify" -> "notify" [] Commit = "failnomark" -> "nomark"
              [] OTHER -> "off"
(* The access log is modelled (every log field constant otherwise, so every other config's state
 * space is unchanged). *)
LogOn == Commit \in LogVariants

Predicates == {"framing", "parsed", "flag", "count", "noover", "kept", "nodisc", "op", "frame", "recv",
               "recvp", "send", "eng", "live", "livefree", "never"}
ASSUME Guard \subseteq Predicates
ASSUME EndApi \in {"off", "main", "noframe", "nogate"}

VARIABLES msg, c
vars == <<msg, c>>

Units == [i \in 1..(3 + msg.b[1] + msg.b[2]) |->
           IF i = 3 + msg.b[1] + msg.b[2] THEN [m |-> 3, i |-> 0] ELSE IF i <= 1 + msg.b[1] THEN [m |-> 1, i |-> i - 1] ELSE [m |-> 2, i |-> i - msg.b[1] - 2]]
Len1 == 2 + msg.b[1] + msg.b[2]
T == Len1 + 1                                        \* the last unit: the second connection's only head
Top(x) == IF x.cid = 1 THEN Len1 ELSE T              \* the end of this connection's input
EndOf(m) == IF m = 1 THEN 1 + msg.b[1] ELSE Len1 + (IF m = 3 THEN 1 ELSE 0)
Min(a, b) == IF a < b THEN a ELSE b
Avail(x) == Top(x) - x.cur - x.kept - x.raw - x.eng       \* units still on the wire
Stream(x) == msg.r[x.cm] # "plain"
Chunked(x) == msg.k[x.cm] = "chunked"

Tag(x, t)      == [x EXCEPT !.e = @ \cup {t}]
TagIf(x, p, t) == IF p THEN Tag(x, t) ELSE x
Closed0(x) == [x EXCEPT !.st = "CLOSED", !.op = 0, !.keep = FALSE, !.fr = "none",
                        !.closing = x.rq # <<>> \/ x.sg # 0,
                        !.com = x.com /\ Commit # "unmark"]   \* the end of a connection keeps the commit

EndKeep(x)     == IF Flags THEN [x EXCEPT !.keep = FALSE] ELSE x
(* kl_http_request_end_keepalive accepted for the request in progress: keep-alive ends (monotone). *)
EndCall(x)     == [x EXCEPT !.keep = FALSE, !.eg = @ \cup {x.gen}]
EndChoices(x)  == IF EndApi = "off" THEN {x} ELSE {x, EndCall(x)}
(* The upgrade taken at the dispatch: the connection leaves HTTP/1.1 and lives on. After an accepted
 * call that is a reuse the call said would not happen. "main" declines it then. *)
Upgraded(x)    == TagIf([Closed0(x) EXCEPT !.died = TRUE], x.gen \in x.eg, "reused_after_end")
UpgradeTaken(x) == EndApi # "off" /\ (EndApi = "nogate" \/ x.gen \notin x.eg)

Init ==
  /\ \E b1 \in 0..MaxBody, b2 \in 0..MaxBody2, r1, r2 \in {"plain", "stream", "astream"}, k1 \in {"cl", "chunked"} :
       /\ (b1 = 0 => k1 = "cl") /\ (b2 = 0 => r2 # "astream")
       /\ msg = [b |-> <<b1, b2, 0>>, r |-> <<r1, r2, "plain">>, k |-> <<k1, "cl", "cl">>]
  /\ c = [st |-> "READING", gen |-> 1, cid |-> 1, closing |-> FALSE, cm |-> 1, rem |-> 0,
          cur |-> 0, kept |-> 0, raw |-> 0, eng |-> 0,
          keep |-> FALSE, rbc |-> FALSE, rbr |-> 0, ovr |-> FALSE, disc |-> FALSE, paused |-> FALSE, ow |-> FALSE,
          resp |-> "none", sg |-> 0, sf |-> FALSE,
          rq |-> IF Model = "C" THEN <<1>> ELSE <<>>,
          op |-> 0, own |-> <<>>, work |-> {}, fr |-> "none", ph |-> "run",
          disp |-> <<0, 0, 0, 0>>, ans |-> <<0, 0, 0, 0>>, org |-> "none", g2 |-> 0,
          want |-> FALSE, died |-> FALSE, hn |-> FALSE, pd |-> FALSE, nt |-> 0, nest |-> 0, drn |-> FALSE, lr |-> "none", e |-> {},
          carry |-> FALSE, fh |-> 0, cf |-> FALSE, ch |-> 0,
          eg |-> {},   \* eg: the requests whose kl_http_request_end_keepalive returned 0
          \* The response commit of the request in progress (constant when Commit = "off"): com
          \* (kl_http_response_committed), wasc (it answered 1 in this lifetime), cv (the configuration:
          \* status, headers, framing, body; a bounded version), fo (a file body's descriptor is the
          \* response's), rel (descriptors the response closed), tk (descriptors it took from the
          \* caller), cs and os (cv and <<fo, rel, tk>> when it committed), rf (a setter was refused),
          \* pc (the previous lifetime ended committed).
          com |-> FALSE, wasc |-> FALSE, cv |-> 0, cs |-> 0, fo |-> 0, rel |-> 0, tk |-> 0,
          os |-> <<0, 0, 0>>, rf |-> FALSE, pc |-> FALSE,
          \* The terminal send failure (constant unless SendFail # "off"): fe (ghost: a send of this
          \* response failed on its transport in this lifetime), tf (the response records it:
          \* stream_error, and the connection's kl_internal_http_conn_tls_failed mark), pf (ghost: the slot's
          \* previous lifetime ended failed), ss (the connection's mark: kl_internal_http_conn_tls_failed set
          \* tls_failed, tls_shutdown_sent and tls_shutdown_abandoned; per connection, cleared at the
          \* release).
          fe |-> FALSE, tf |-> FALSE, pf |-> FALSE, ss |-> FALSE,
          \* The access log (constant unless LogOn): al (the code's access_logged: cleared by
          \* conn_init_response at the head's dispatch, set by conn_log_access), lg (ghost: entries
          \* written in this response lifetime, at most 2 kept), lo (ghost: the last entry's
          \* outcome, "none", "ok" (KL_HTTP_ACCESS_COMPLETED) or "fail" (KL_HTTP_ACCESS_FAILED)).
          al |-> FALSE, lg |-> 0, lo |-> "none"]

(* ---------------- the guard of the one transition into the next request ---------------- *)
GuardOK(x) ==
  /\ "parsed" \in Guard => x.rbc \/ msg.b[x.cm] = 0   \* the parser itself reached the end of the framing
                                                    \* (request_body_complete, or no body was declared)
  /\ "flag"   \in Guard => x.rbc                    \* request_body_complete alone
  /\ "count"  \in Guard => x.rbc \/ (~Chunked(x) /\ x.rbr >= msg.b[x.cm])  \* conn_body_framing_complete
  /\ "noover" \in Guard => ~x.ovr                   \* ~request_overrun
  /\ "kept"   \in Guard => x.kept = 0               \* body_kept == 0
  /\ "framing" \in Guard => IF Chunked(x) THEN x.rbc
                               ELSE msg.b[x.cm] <= x.rbr /\ (x.rbc \/ msg.b[x.cm] = 0)
  /\ "nodisc" \in Guard => ~x.disc
  /\ "frame"  \in Guard => x.nest = 0              \* dispatch_depth = 0
  /\ "recvp"  \in Guard => Tls \/ x.rq = <<>>       \* no receive posted, plaintext only
  /\ "livefree" \in Guard => x.ph # "cancel"        \* the free has not begun
  /\ "op"     \in Guard => x.op = 0                 \* no suspension pending
  /\ "recv"   \in Guard => x.rq = <<>>              \* no receive posted
  /\ "send"   \in Guard => x.sg = 0                 \* no send posted
  /\ "eng"    \in Guard => x.eng = 0                \* the TLS engine holds nothing
  /\ "live"   \in Guard => x.ph = "run"             \* the server's loop is running

GuardNever(x) == "never" \in Guard                   \* a design that never reuses (a trivially safe Buggy)

(* ---------------- the response commit ---------------- *)
(* The head is handed to an output: the answer is driven (SENDING: the readiness send assembles the
 * head, kl_internal_http_response_build_iovec / the file head of kl_internal_http_response_send_driven, in the same
 * transition that leaves the frame; a completion loop posts what it assembled), a stream is begun
 * (Resp), or the application sends the response itself (AppSend: kl_http_response_send on readiness,
 * in a frame or not). kl_http_response_committed answers 1 from here on; the configuration and its
 * ownership are recorded as they were. *)
Mark(x) == IF Commit = "off" \/ x.com THEN x
           ELSE [x EXCEPT !.com = TRUE, !.wasc = TRUE, !.cs = x.cv, !.os = <<x.fo, x.rel, x.tk>>]
Cap(n) == IF n < 2 THEN n + 1 ELSE n
(* A setter on a mutable response: "cfg" (kl_http_response_status, _header, a buffered body setter,
 * enable_drain, a begin's configuration) changes the configuration; "file" (kl_http_response_file)
 * takes the caller's descriptor and closes the one it replaces. *)
Accept(x, k) == IF k = "cfg" THEN [x EXCEPT !.cv = Cap(@)]
                ELSE [x EXCEPT !.rel = IF x.fo = 1 THEN Cap(@) ELSE @, !.fo = 1, !.tk = Cap(@)]
(* The same setter on a committed response: refused, nothing changes (main). *)
Refuse(x, k) == CASE Commit = "nogate" -> Accept(x, k)
                  [] Commit = "release" /\ k = "file" /\ x.fo = 1 -> [x EXCEPT !.rel = Cap(@), !.rf = TRUE]
                  [] Commit = "transfer" /\ k = "file" -> [x EXCEPT !.tk = Cap(@), !.rf = TRUE]
                  [] OTHER -> [x EXCEPT !.rf = TRUE]

(* ---------------- the access log ---------------- *)
(* conn_log_access(c, o): at most one entry per response (access_logged), only for a committed one
 * (kl_http_response_committed), so the status is the committed one and none is invented. The
 * ghost tags judge each entry: a second one in a lifetime, one for an uncommitted response, a
 * COMPLETED for a response whose send failed (fe), a FAILED for one the driver completed. *)
Log(x, o, done) ==
  IF ~LogOn THEN x
  ELSE IF x.al THEN x
  ELSE IF ~x.com /\ Commit # "loguncommitted" THEN x
  ELSE LET t1 == TagIf(x, x.lg >= 1, "log_twice")
           t2 == TagIf(t1, ~x.com, "log_uncommitted")
           t3 == TagIf(t2, o = "ok" /\ x.fe, "log_ok_failed")
           t4 == TagIf(t3, o = "fail" /\ done, "log_fail_completed")
       IN [t4 EXCEPT !.al = TRUE, !.lg = Min(@ + 1, 2), !.lo = o]
(* conn_send_complete (conn_finished_outcome): the driver finished the response. COMPLETED unless it
 * failed (stream_error: tf) or is a stream left without its end (resp "open"; a HEAD answer has
 * none to give). `done` is the truth the entry is judged by: no send of it failed (the ghost fe)
 * and it is not an open stream. "logfailfinish" reports FAILED regardless. *)
FinishLog(x) ==
  LET head == HeadReq /\ x.cm = 1
      done == ~x.fe /\ (x.resp # "open" \/ head)
      o == IF Commit = "logfailfinish" \/ x.tf \/ (x.resp = "open" /\ ~head) THEN "fail" ELSE "ok"
  IN Log(x, o, done)
(* kl_internal_http_conn_log_ended: the connection ends under a committed response the driver did not finish
 * (kl_internal_http_server_conn_release, the first call; kl_internal_http_conn_pool_end_sessions in the free): FAILED.
 * The model does not track whether a readiness direct send had put all of the response out before
 * that end (conn_response_transmitted's COMPLETED case): that refinement is left to the tests.
 * "logokfail" reports a failed response COMPLETED; "logskipend" writes nothing. *)
EndLog(x) ==
  IF Commit = "logskipend" THEN x
  ELSE Log(x, IF Commit = "logokfail" /\ x.tf THEN "ok" ELSE "fail", FALSE)
(* The release's last call (Release): finds the entry written. "logdouble" ignores access_logged. *)
AgainLog(x) == IF Commit = "logdouble" THEN EndLog([x EXCEPT !.al = FALSE]) ELSE EndLog(x)
(* A lifetime ends (Reuse: kl_http_response_reset; Release: kl_http_response_free): a committed
 * response must have had its entry. The ghost count starts over; access_logged does not (the code
 * clears it only at the next head's conn_init_response). *)
LogLifetimeEnd(x) ==
  [TagIf(x, LogOn /\ x.com /\ x.lg = 0, "log_missed") EXCEPT !.lg = 0, !.lo = "none"]

(* ---------------- leaving a request ---------------- *)
Reuse(x) ==
  LET pos == x.cur + x.kept + x.raw
      t1 == TagIf(x,  x.rem > 0,               "unfinished")
      t2 == TagIf(t1, x.op # 0,                "op_pending")
      t3 == TagIf(t2, x.rq # <<>>,             "recv_posted")
      t4 == TagIf(t3, x.sg # 0,                "send_posted")
      t5 == TagIf(t4, pos > EndOf(x.cm),       "input_lost")
      t6 == LogLifetimeEnd(TagIf(TagIf(TagIf(t5, x.rem > 0, x.org), x.gen \in x.eg, "reused_after_end"),
                  x.fe, "failed_reused"))
      y  == [t6 EXCEPT !.st = "READING", !.gen = @ + 1, !.rem = 0, !.keep = FALSE, !.cur = pos,
                       !.kept = 0, !.raw = 0, !.rbc = FALSE, !.rbr = 0, !.ovr = FALSE, !.disc = FALSE,
                       !.paused = FALSE, !.ow = FALSE, !.resp = "none", !.org = "none",
                       !.lr = x.resp, !.pd = FALSE, !.hn = Tls /\ x.eng > 0,
                       \* conn_keepalive_reset -> kl_http_response_reset: a fresh response lifetime
                       !.pc = x.com, !.com = FALSE, !.wasc = FALSE, !.cv = 0, !.cs = 0, !.fo = 0,
                       !.rel = 0, !.tk = 0, !.os = <<0, 0, 0>>, !.fe = FALSE, !.tf = FALSE]
  IN \* The next request may be held in the TLS engine: marked for the carry pass (readiness: pending(),
     \* completion: after every kept-alive TLS answer), never read on in this frame.
     IF CarryPass /\ Tls /\ (y.eng > 0 \/ Model = "C") THEN [y EXCEPT !.carry = TRUE, !.fr = "none"]
     ELSE IF Tls /\ y.eng > 0 THEN [y EXCEPT !.fr = "drive"]
     ELSE IF Model = "C" /\ (x.rq = <<>> \/ (~Tls /\ ~PostOnce))
       THEN [y EXCEPT !.rq = Append(@, y.gen), !.fr = "none"]
     ELSE [y EXCEPT !.fr = "none"]

(* The connection ends. What is posted stays posted until it retires; the slot is released after.
 * The end is the release's first call (kl_internal_http_server_conn_release), which writes the access log
 * entry of a committed response not yet logged (EndLog), before anything is freed. *)
Closed(x) == [EndLog(x) EXCEPT !.st = "CLOSED", !.op = 0, !.keep = FALSE, !.fr = "none",
                       !.closing = x.rq # <<>> \/ x.sg # 0,
                       !.com = x.com /\ Commit # "unmark"]    \* a transport failure keeps the commit
EndConn(x) ==
  LET y == [x EXCEPT !.keep = FALSE, !.cur = @ + x.kept + x.raw, !.kept = 0, !.raw = 0, !.fr = "none"]
  IN IF x.rem > 0 \/ x.ovr \/ x.kept + x.raw > 0
       THEN [y EXCEPT !.st = "DRAIN",
                      !.rq = IF Model = "C" /\ @ = <<>> THEN <<x.gen>> ELSE @]
       ELSE Closed(y)

(* conn_send_complete: the response's send returned 0 and the driver finishes it; the access log
 * entry is written first (FinishLog). A response whose send failed reaching it is a failed response
 * finished as if delivered. *)
Finish(x) ==
  LET y == [FinishLog(TagIf(x, x.fe, "failed_delivered")) EXCEPT !.ans[x.gen] = @ + 1, !.sg = 0, !.sf = FALSE]
  IN IF y.keep /\ ~y.drn /\ (y.resp # "open" \/ (HeadReq /\ y.cm = 1)) /\ y.gen < 4 /\ GuardOK(y) /\ ~GuardNever(y) THEN Reuse(y) ELSE EndConn(y)

(* A failed response's send: kl_internal_http_response_send_driven refuses it (stream_error, -1), and the
 * driver closes the connection (kl_internal_http_conn_on_writable: CLOSED); the release logs it FAILED. *)
FailEnd(x) == [Closed(x) EXCEPT !.died = TRUE]

(* The connection is SENDING and a frame drives it. *)
Drive(x0) ==
  LET x == Mark([x0 EXCEPT !.st = "SENDING", !.fr = "none"]) IN
  IF Model = "R" THEN IF x.tf THEN {FailEnd(x)} ELSE {Finish(x), x}
  ELSE IF EarlyReuse THEN {[Finish(x) EXCEPT !.sg = x.gen, !.sf = TRUE]}
  ELSE IF x.resp # "none" /\ x.sg = 0 THEN {Finish(x)}     \* a stream already out (comp_tls_send_stream)
  ELSE {[x EXCEPT !.sg = IF @ = 0 THEN x.gen ELSE @, !.sf = TRUE,
                  !.rq = IF x.disc /\ @ = <<>> THEN <<x.gen>> ELSE @]}

StreamSend(x) == IF Model = "C" /\ x.sg = 0 THEN [x EXCEPT !.sg = x.gen, !.sf = FALSE] ELSE x
Resp(x, r) == IF r = x.resp THEN x ELSE StreamSend(Mark([x EXCEPT !.resp = r]))   \* a begin commits
(* The answers a callback can leave: buffered, or streamed (its stream ended, or not). *)
Answers(x) == IF x.tf THEN {x} ELSE   \* a failed response is committed: no begin is taken
              {Resp(x, r) : r \in IF x.resp = "none" THEN {"none", "open", "ended"}
                                  ELSE IF x.resp = "open" THEN {"open", "ended"} ELSE {"ended"}}
Answer(x) == UNION {Drive(y) : y \in Answers(x)}

(* kl_async_suspend: refused (the callback answers instead) while one is pending. *)
Suspend(x, o) ==
  IF x.op # 0 \/ Len(x.own) >= MaxSus THEN {}
  ELSE LET n == Len(x.own) + 1 IN
       {[x EXCEPT !.st = "SUSP", !.op = n, !.own = Append(@, x.gen), !.work = @ \cup {n},
                  !.fr = "none", !.org = IF x.rem > 0 THEN o ELSE @]}

(* The refusal of input after the end: what it is decided by, and where it is applied.
 *   "ingest"  request_body_complete, at the entry of the body core only
 *   "e2"      request_body_complete, there and at every site that reads or posts
 *   "e2f"     conn_body_framing_complete, there and at every site that reads or posts
 *   "ingestf" conn_body_framing_complete, at the entry of the body core only
 *   "e2d"     kl_http_conn_body_done (request_body_complete, or no body declared), there and at every
 *             site that reads or posts (kl_http_conn_body_read_stopped) *)
Ended(x) == x.rbc \/ (~Chunked(x) /\ msg.b[x.cm] <= x.rbr)
BodyDone(x) == x.rbc \/ msg.b[x.cm] = 0               \* kl_http_conn_body_done
Refused(x) == (PastInput \in {"ingest", "e2"} /\ x.rbc) \/ (PastInput \in {"ingestf", "e2f"} /\ Ended(x))
              \/ (PastInput = "e2d" /\ BodyDone(x))
NoRead(x) == (PastInput = "e2" /\ x.rbc) \/ (PastInput = "e2f" /\ Ended(x))      \* per site
             \/ (PastInput = "e2d" /\ BodyDone(x))

(* Wait in READING_BODY for more input (comp_start_body_read; the readiness READ interest). *)
Wait(x0) ==
  LET x == [x0 EXCEPT !.st = "BODY", !.fr = "none"] IN
  IF NoRead(x) THEN {x}                  \* nothing more is read
  ELSE IF Tls /\ x.eng > 0 /\ ~x.paused /\ x.rq = <<>> THEN {[x EXCEPT !.fr = "drive"]}
  ELSE {[x EXCEPT !.paused = TRUE]} \cup
       {[x EXCEPT !.paused = FALSE, !.rq = IF Model = "C" /\ @ = <<>> THEN <<x.gen>> ELSE @]}

(* A resume that awaits the body (kl_async_complete; kl_internal_http_comp_resume): with CarryPass, body
 * input it holds (the engine; on a completion loop over TLS, whatever the engine holds) is marked for
 * the carry pass, never read in the resume's frame. Otherwise as Wait. *)
ResumeWait(x0) ==
  LET x == [x0 EXCEPT !.st = "BODY", !.fr = "none"] IN
  IF CarryPass /\ ~NoRead(x) /\ Tls /\ (Model = "C" \/ x.eng > 0)
    THEN {[x EXCEPT !.carry = TRUE, !.paused = p] : p \in BOOLEAN}
  ELSE Wait(x0)

(* The parser takes n units for the current request: what it needs, the rest is over-read. *)
Take(x, n) ==
  LET used == Min(n, x.rem)
      y == [x EXCEPT !.cur = @ + n, !.rem = @ - used, !.rbc = (x.rem > 0 /\ x.rem = used) \/ @]
      z == IF x.rem > 0 /\ x.rem = used THEN [y EXCEPT !.nt = @ + 1] ELSE y      \* on_complete
  IN IF n > used THEN EndKeep([z EXCEPT !.ovr = TRUE]) ELSE z
(* The parser's own verdict, which the model keeps apart from the truth (rem) and from what was
 * received (rbr). They differ only under ParserGap. *)
PDone(x) == x.rem = 0 \/ x.pd
Early(x) == IF ParserGap /\ x.rem > 0 THEN {x, [x EXCEPT !.pd = TRUE, !.rbc = TRUE]} ELSE {x}

Invoke(x, o) == Answer([x EXCEPT !.org = IF x.rem > 0 THEN o ELSE @]) \cup Suspend(x, o)

(* A parked streaming handler is driven by the reader callbacks of a feed (Take already applied). *)
Fed(x, o) ==
  IF ~PDone(x)
    THEN Wait(x) \cup Answer(EndKeep([x EXCEPT !.org = o])) \cup Suspend(x, o)
    ELSE Answer(x) \cup Suspend(x, o) \cup (IF PastEnd THEN Wait(x) ELSE {})

Plain(x) == IF PDone(x) THEN Invoke(x, "none") ELSE Wait(x)

(* A reader callback ends the feed after the k-th of the units in hand (the chunked decoder's caller
 * stop, conn_body_feed_stop: the callback suspended, selected an answer, or paused the read). Only a
 * chunked body is fed one chunk per on_data; the Content-Length parser hands a read to one on_data.
 * k ends no body: the terminal chunk delivers no on_data, so its on_complete waits with the rest.
 * The `left` units after the k-th are kept in order at the front of read_buf (body_kept), already
 * accounted, for the resume or the un-pause, which feeds them first. A plain route may only pause. *)
StopFeed(y, left, o) ==
  LET z == [y EXCEPT !.kept = left, !.fr = "none"] IN
  {[z EXCEPT !.st = "BODY", !.paused = TRUE]}
  \cup (IF Stream(y) THEN Suspend(z, o) \cup Answer(EndKeep([z EXCEPT !.org = o])) ELSE {})
Stops(x, n, acc, o) ==   \* x before the take; n units in hand; acc of them already accounted by the caller
  IF ~Chunked(x) THEN {}
  ELSE UNION {StopFeed(TagIf([Take(x, k) EXCEPT !.rbr = @ + acc], x.cur + k > EndOf(x.cm), "next_in_body"),
                       n - k, o) : k \in 1..(Min(n, x.rem) - 1)}

(* The on_data that carried a Content-Length body's last unit stopped delivery (suspended, answered,
 * paused): the parser reports the end to the connection (kl_internal_http_request_body_complete), which owes
 * on_complete (body_complete_owed, `ow`) instead of running it; the resume delivers it (Deliver). A
 * chunked body has no such case: its terminal chunk, read with that on_data, is kept (Stops). *)
OwedStop(y, o) ==
  LET z == [y EXCEPT !.fr = "none"] IN
  {[z EXCEPT !.st = "BODY", !.paused = TRUE]}
  \cup (IF Stream(y) THEN Suspend(z, o) \cup Answer(EndKeep([z EXCEPT !.org = o])) ELSE {})   \* not reused
  \* on_data suspends and completes the suspension in its own frame, and the resume awaits the body:
  \* the on_complete is owed (the resume's iteration) and the drive's exit marks it for the carry pass
  \* (completion: comp_start_body_read, the TLS body loop's stop; readiness: the transition)
  \cup (IF Stream(y) /\ CarryPass /\ Owe \in {"defer", "selfnomark"}
          THEN {[z EXCEPT !.st = "BODY", !.paused = FALSE, !.carry = (Owe # "selfnomark")]} ELSE {})
Owed(x, n, acc, o) ==
  IF Chunked(x) \/ x.rem = 0 \/ n < x.rem THEN {}
  ELSE LET y == [Take(x, n) EXCEPT !.rbr = @ + acc, !.nt = x.nt] IN
       IF Owe = "now" THEN OwedStop(Tag([y EXCEPT !.nt = @ + 1], "complete_while_stopped"), o)
       ELSE OwedStop([y EXCEPT !.ow = TRUE], o)
(* conn_deliver_owed: the resume that awaits the body, or the un-pause, runs the owed on_complete once
 * (after kept units, which a Content-Length end never leaves); a plain route's handler then runs. *)
Deliver(x) ==
  IF x.paused \/ Owe = "drop" THEN {[x EXCEPT !.st = "BODY", !.fr = "none"]}
  ELSE LET y == [x EXCEPT !.ow = FALSE, !.nt = @ + 1, !.st = "BODY", !.fr = "none"] IN
       IF Stream(y) THEN Fed(y, "resumed_suspend") ELSE Plain(y)

(* conn_ingest_body on n units at the front of read_buf (already removed from kept / eng / the wire). *)
BodyIn(x0, n) ==
  LET x == [TagIf(x0, x0.raw > 0, "body_gap") EXCEPT !.cur = @ + x0.raw, !.raw = 0] IN   \* read_buf starts over
  IF x.paused /\ ~BodyDone(x)   \* paused: received anyway (a TLS record's rest, a posted receive), kept
    THEN {[x EXCEPT !.kept = @ + n, !.rbr = @ + n, !.st = "BODY", !.fr = "none"]}
  ELSE IF ~PDone(x)
    THEN LET y == [Take(x, n) EXCEPT !.rbr = @ + n]
             z == TagIf(y, x.cur + Min(n, x.rem) > EndOf(x.cm), "next_in_body") IN
         UNION {IF Stream(x) THEN Fed(w, "fed_suspend") ELSE Plain(w) : w \in Early(z)}
         \cup Stops(x, n, n, "fed_suspend") \cup Owed(x, n, n, "fed_suspend")
  ELSE IF Refused(x)                                    \* conn_note_overrun
    THEN Wait(EndKeep([x EXCEPT !.cur = @ + n, !.ovr = TRUE]))
  ELSE LET p == Tag(x, "fed_past_end") IN
  IF msg.b[x.cm] = 0 /\ ~x.rbc                          \* the parser still owes message-complete
    THEN LET y == EndKeep([p EXCEPT !.cur = @ + n, !.ovr = TRUE, !.rbc = TRUE]) IN
         IF Stream(x) THEN Wait(y) ELSE Invoke([y EXCEPT !.disp[x.gen] = @ + 1], "none")
  ELSE IF ~Chunked(x) \/ ~x.rbc                         \* llhttp starts the next message in place
    THEN {TagIf(Tag([p EXCEPT !.cur = @ + n, !.keep = k], "next_in_body"),    \* and rewrites keep_alive
                k /\ ~x.keep, "keep_rewritten") : k \in BOOLEAN}
  ELSE LET y == EndKeep([p EXCEPT !.cur = @ + n, !.ovr = TRUE, !.nt = @ + 1]) IN   \* KL_HTTP1_CHUNK_DONE again
       IF Stream(x) THEN Wait(y) ELSE Invoke([y EXCEPT !.disp[x.gen] = @ + 1], "none")

(* conn_dispatch_request_body: a head unit, then `left` units read with it. *)
HeadIn(x0, left) ==
  LET u  == Units[x0.cur + 1]
      x1 == TagIf(x0, x0.ph = "stopped", "start_after_run")
      x2 == TagIf(x1, x0.ph = "cancel", "start_in_free")
      m  == u.m
      x  == [x2 EXCEPT !.cm = m, !.rem = msg.b[m], !.cur = @ + 1, !.rbr = left, !.fr = "none",
                       !.disp[x0.gen] = @ + 1, !.resp = "none", !.pd = FALSE, !.nt = 0,
                       !.fh = @ + 1, !.ch = IF x0.cf THEN x0.gen ELSE @,
                       \* conn_init_response: the request's response starts its one entry
                       !.al = IF LogOn /\ Commit # "lognoreset" THEN FALSE ELSE @]
  IN IF u.i # 0 THEN {Tag(x0, "body_as_head")}
     ELSE UNION { LET y0 == [x EXCEPT !.keep = k /\ ~x.drn, !.want = k /\ ~x.drn] IN
       UNION { UNION { IF up /\ UpgradeTaken(y) THEN {Upgraded(y)} ELSE
       CASE msg.b[m] = 0 ->
              LET z == Take(y, left) IN
              IF msg.r[m] = "plain" THEN Invoke(z, "none")
              ELSE Invoke(z, "none") \cup (IF PastEnd THEN Wait(z) ELSE {})
         [] msg.b[m] > 0 /\ msg.r[m] = "plain" ->
              Plain(Take(y, left)) \cup Stops([y EXCEPT !.st = "BODY"], left, 0, "early")
              \cup Owed([y EXCEPT !.st = "BODY"], left, 0, "early")
         [] msg.b[m] > 0 /\ msg.r[m] = "stream" ->
              LET z == Take(y, left) IN
              (IF z.rem > 0 THEN Invoke(z, "early") \cup Wait(z)
               ELSE Invoke(z, "none") \cup (IF PastEnd THEN Wait(z) ELSE {}))
              \* paused in the feed: the handler runs after it and answers, suspends or parks
              \cup UNION {Invoke([w EXCEPT !.st = "READING", !.paused = TRUE], "early") \cup {w} :
                         w \in {v \in Stops([y EXCEPT !.st = "BODY"], left, 0, "early")
                                       \cup Owed([y EXCEPT !.st = "BODY"], left, 0, "early") : v.st = "BODY"}}
         [] OTHER ->   \* the handler runs before the leftover is fed
              Answer(EndKeep([y EXCEPT !.raw = left, !.org = "async_answer"]))
              \cup {EndKeep([z EXCEPT !.kept = left]) : z \in Suspend(y, "async_suspend")}
              \cup (IF left = 0 THEN Wait(y)
                    ELSE UNION {Fed(Take(w, left), "leftover_suspend") :
                                w \in {[y EXCEPT !.st = "BODY"]} \cup
                                      (IF ResumeInFeed /\ ~D /\ Model = "C" /\ ~Tls
                                         THEN {[y EXCEPT !.st = "BODY", !.rq = Append(@, y.gen)]}
                                         ELSE {})}
                         \cup Stops([y EXCEPT !.st = "BODY"], left, 0, "leftover_suspend")
                         \cup Owed([y EXCEPT !.st = "BODY"], left, 0, "leftover_suspend"))
       : y \in EndChoices(y0) } : up \in (IF EndApi = "off" THEN {FALSE} ELSE BOOLEAN) }
       : k \in BOOLEAN }

\* The head parser is given n units while the connection is not waiting for a head: comp_on_read's
\* last branch, comp_drive_reading. The request parser continues wherever it stands, and when it
\* reports the message complete the request is dispatched again: kl_internal_http_conn_dispatch_request with
\* nothing left over, so a declared body is awaited again though the parser has had all of it.
OffPhase(x, n) ==
  IF x.rem = 0 THEN {Tag([x EXCEPT !.cur = @ + n], "head_before_terminal")}
  ELSE LET used == Min(n, x.rem)
           y == [x EXCEPT !.cur = @ + n, !.rem = @ - used, !.rbr = @ + n] IN
       IF y.rem > 0 THEN {[y EXCEPT !.rq = Append(@, x.gen)]}
       ELSE LET z == [y EXCEPT !.disp[x.gen] = @ + 1] IN
            CASE msg.r[x.cm] = "plain"  -> Wait(z)
              [] msg.r[x.cm] = "stream" -> Answer(z) \cup Suspend(z, "none") \cup Wait(z)
              [] OTHER -> Answer(EndKeep(z)) \cup Suspend(EndKeep(z), "none") \cup Wait(z)

(* ---------------- actions ---------------- *)
Frozen == c.e \cap {"body_as_head", "next_in_body", "head_before_terminal"} # {}
Running == c.ph = "run" /\ c.nest = 0 /\ c.fr = "none" /\ ~Frozen
Callable == c.ph # "done" /\ c.nest = 0 /\ c.fr = "none" /\ ~Frozen
\* fh and cf describe the frame in progress; once no frame drives the connection (fr = "none", no
\* nested frame) they are reset, so they add no states between frames. A count above one is kept for
\* OneHeadPerFrame to see.
Norm(y) == IF y.fr = "none" /\ y.nest = 0 /\ y.fh <= 1 THEN [y EXCEPT !.fh = 0, !.cf = FALSE] ELSE y
Step(S) == c' \in {Norm(y) : y \in S} /\ UNCHANGED msg

NewFrame(x) == [x EXCEPT !.fh = 0, !.cf = FALSE]   \* a drive opens a frame of its own

ReadEvent ==
  /\ Running /\ Model = "R"
  /\ LET f == NewFrame(c) IN
     \/ /\ c.st = "READING"
        /\ \E j \in 1..Avail(c) :
             IF Tls THEN \E n \in 1..(c.eng + j) : Step(HeadIn([f EXCEPT !.eng = @ + j - n], n - 1))
             ELSE Step(HeadIn(f, j - 1))
     \/ /\ c.st = "BODY" /\ ~c.paused /\ ~NoRead(c) /\ c.kept > 0   \* kept bytes before any read
        /\ LET k == c.kept IN Step(BodyIn([f EXCEPT !.kept = 0, !.rbr = @ - k], k))
     \/ /\ c.st = "BODY" /\ ~c.paused /\ ~NoRead(c) /\ c.kept = 0
        /\ \E j \in 1..Avail(c) :
             IF Tls THEN \E n \in 1..(c.eng + j) : Step(BodyIn([f EXCEPT !.eng = @ + j - n], n))
             ELSE Step(BodyIn(f, j))

(* comp_on_read: the oldest posted receive completes with j units. *)
RecvDone ==
  /\ Running /\ Model = "C" /\ c.rq # <<>>
  /\ \E j \in 1..Avail(c) :
       LET g == Head(c.rq)
           x == TagIf([NewFrame(c) EXCEPT !.rq = Tail(@)], Len(c.rq) > 1 /\ g # c.gen, "recv_foreign")
           h == [x EXCEPT !.eng = @ + j]
       IN CASE c.st = "CLOSED" -> Step({x})
            [] c.st = "DRAIN" \/ (c.st = "SENDING" /\ c.disc) ->
                 Step({[x EXCEPT !.cur = @ + x.kept + x.raw + j + x.eng, !.kept = 0, !.raw = 0, !.eng = 0]})
            [] c.st \in {"READING", "BODY"} /\ Tls ->
                 IF c.st = "BODY" /\ x.paused THEN Step({h})
                 ELSE Step({[h EXCEPT !.fr = "drive"]})
            [] c.st = "READING" /\ ~Tls -> Step(HeadIn(x, j - 1))
            [] c.st = "BODY" /\ ~Tls -> Step(BodyIn(x, j))
            [] OTHER -> IF Tls THEN Step({h})
                        ELSE IF OffState = "park" THEN Step({[x EXCEPT !.raw = @ + j]})
                        ELSE IF OffState = "end" THEN Step({EndConn([x EXCEPT !.raw = @ + j, !.op = 0])})
                        \* kl_internal_http_conn_stray_input: keep-alive ends; a suspended request whose body is
                        \* not over keeps the bytes for the resume that awaits it (body_kept), anything
                        \* else is an overrun and read_buf starts over (the bytes are off the connection)
                        ELSE IF OffState = "stray" THEN
                          LET y == [x EXCEPT !.keep = FALSE, !.rbr = @ + j] IN   \* request_body_received += n
                          IF c.st = "SUSP" /\ ~BodyDone(x) THEN Step({[y EXCEPT !.kept = @ + j]})
                          ELSE Step({[y EXCEPT !.ovr = TRUE, !.cur = @ + x.raw + x.kept + j, !.raw = 0, !.kept = 0]})
                        ELSE Step(OffPhase(x, j))

(* Input the TLS engine holds is read before the frame returns. Stops when the state moves on. *)
Redrive ==
  /\ c.fr = "drive" /\ ~Frozen
  /\ IF c.eng = 0 \/ c.st \notin {"READING", "BODY"} \/ (c.st = "BODY" /\ NoRead(c))
        \/ (c.st = "BODY" /\ (c.kept > 0 \/ (c.paused /\ Model = "C")))
       THEN Step({[c EXCEPT !.fr = "none",
                  !.rq = IF Model = "C" /\ @ = <<>> /\ c.eng = 0 /\ (c.st = "READING" \/ (c.st = "BODY" /\ ~NoRead(c) /\ c.kept = 0)) THEN <<c.gen>> ELSE @]})
       ELSE \E n \in 1..c.eng :
              LET x == [c EXCEPT !.eng = @ - n] IN
              IF c.st = "READING" THEN Step(HeadIn(x, n - 1)) ELSE Step(BodyIn(x, n))

SendProgress == Running /\ Model = "R" /\ c.st = "SENDING"
                /\ Step({IF c.tf THEN FailEnd(NewFrame(c)) ELSE Finish(NewFrame(c))})

(* comp_on_write: the posted send is out. Its response ends only if it carried the response's end. *)
SendDoneC ==
  /\ Running /\ Model = "C" /\ c.sg # 0
  /\ LET x == TagIf(NewFrame(c), c.sg # c.gen, "send_foreign") IN
     IF c.sf /\ c.st \notin {"DRAIN", "CLOSED"} THEN Step({Finish(x)})
     ELSE Step({[x EXCEPT !.sg = 0, !.sf = FALSE]})

(* kl_async_complete with the token of suspension t: accepted only for the pending one. *)
Resume(t) ==
  /\ Callable /\ t \in c.work
  /\ \E again \in BOOLEAN :    \* another holder of the same token may present it again later
     LET x0 == IF again /\ c.op = t THEN NewFrame(c) ELSE [NewFrame(c) EXCEPT !.work = @ \ {t}] IN
     IF c.op # t /\ ~(TokenBySlot /\ c.op # 0) THEN Step({x0})
     ELSE \E x \in EndChoices([TagIf(x0, c.own[t] # c.gen, "token_foreign") EXCEPT !.op = 0]) :
          Step(Answer(x) \cup Suspend(x, "resumed_suspend")
               \cup (IF NestedDrive /\ ~D /\ Tls /\ Model = "C" /\ Stream(x) /\ x.rem > 0 /\ x.kept = 0
                          /\ x.eng > 0 /\ x.rq = <<>>
                       THEN IF CarryPass THEN {[x EXCEPT !.st = "BODY", !.paused = FALSE, !.carry = TRUE]}
                            ELSE {[x EXCEPT !.st = "BODY", !.fr = "drive", !.paused = FALSE, !.nest = x.gen]}
                     ELSE {})
               \cup (IF x.kept > 0
                       THEN IF CarryPass THEN {[x EXCEPT !.st = "BODY", !.fr = "none", !.carry = TRUE]}
                            ELSE LET k == x.kept IN BodyIn([x EXCEPT !.kept = 0, !.rbr = @ - k, !.st = "BODY"], k)
                     ELSE IF x.ow THEN IF CarryPass THEN {[x EXCEPT !.st = "BODY", !.fr = "none", !.carry = TRUE]}
                                       ELSE Deliver(x)
                     ELSE IF (Stream(x) /\ x.rem > 0) \/ (PastEnd /\ (Stream(x) \/ PlainAwait)) THEN ResumeWait(x)
                     ELSE {}))

(* The carry pass drives a marked connection once it can be driven (READING, or a body being read:
 * not paused, not over): body bytes kept across a suspension first, then the engine, as a read of
 * its own (fr = "drive", which Redrive performs; it posts the receive once the engine is empty). *)
Carry ==
  /\ CarryPass /\ Running /\ c.carry
  /\ c.st = "READING" \/ (c.st = "BODY" /\ ~c.paused /\ (~NoRead(c) \/ c.kept > 0 \/ c.ow))
  /\ LET x == [NewFrame(c) EXCEPT !.carry = FALSE, !.cf = TRUE] IN
     IF c.st = "BODY" /\ c.kept > 0   \* kl_internal_http_conn_resume_body: the kept bytes, then an owed on_complete
       THEN LET k == c.kept IN
            Step(UNION {IF w.ow /\ ~w.paused /\ w.st = "BODY" /\ w.kept = 0 THEN Deliver(w) ELSE {w}
                        : w \in BodyIn([x EXCEPT !.kept = 0, !.rbr = @ - k], k)})
     ELSE IF c.st = "BODY" /\ c.ow THEN Step(Deliver(x))
     ELSE Step({[x EXCEPT !.fr = "drive"]})

(* The frame of kl_async_complete goes on after a drive nested in its on_resume, on the state it finds. *)
FrameEnd ==
  /\ c.nest # 0 /\ c.fr = "none" /\ ~Frozen
  /\ LET x == [TagIf(c, c.nest # c.gen, "frame_foreign") EXCEPT !.nest = 0] IN
     CASE c.st = "BODY"    -> Step(Wait(x))
       [] c.st = "SENDING" -> Step(Drive(Tag(x, "driven_twice")))
       [] c.st = "CLOSED"  -> Step({Tag(x, "released_twice")})
       [] OTHER            -> Step({x})

CancelOp ==
  /\ Callable /\ c.op # 0
  /\ Step({IF c.st = "SUSP" THEN [Closed(c) EXCEPT !.died = TRUE]
           ELSE [c EXCEPT !.op = 0]})

(* Request g's callback outside any frame. Its own request (g = gen, in progress), or a kept pointer. *)
InProgress == c.st \in {"BODY", "SENDING", "SUSP"} /\ c.disp[c.gen] > 0
Own(g) == g = c.gen /\ InProgress
May(g) == \/ Own(g) \/ (KeepsPointers /\ ~HandleGen /\ g < c.gen /\ InProgress)
Ext(g, x) == IF g = c.gen THEN x
             ELSE Tag(x, IF c.cid = 2 /\ g < c.g2 THEN "callback_foreign_slot" ELSE "callback_foreign")
Acq(g, x) == TagIf(Ext(g, x), g = c.gen /\ c.ph # "cancel", "acquired_outside")
Wrt(g, x) == TagIf(Ext(g, x), g = c.gen, "written_outside")
Frameless == OutOfFrame /\ ~WriteFrame

ExtSend(g) ==
  /\ Callable /\ May(g) /\ Frameless /\ c.st = "BODY"
  /\ Step({Wrt(g, Mark([c EXCEPT !.st = "SENDING", !.org = IF c.rem > 0 THEN "ext_send" ELSE @]))})
ExtAwait(g) ==
  /\ Callable /\ May(g) /\ Frameless /\ ~LateAwait /\ PastEnd /\ (Stream(c) \/ PlainAwait) /\ c.st = "SENDING"
  /\ Step({Wrt(g, [c EXCEPT !.st = "BODY"])})
ExtSuspend(g) ==
  /\ Callable /\ May(g) /\ OutOfFrame /\ (SuspendFrame => c.ph = "cancel") /\ c.st = "BODY" /\ Stream(c)
  /\ Step({Acq(g, y) : y \in Suspend(c, "ext_suspend")})
ExtResume(g) ==
  /\ Callable /\ May(g) /\ c.st = "BODY" /\ c.paused
  /\ LET x == [NewFrame(c) EXCEPT !.paused = FALSE] IN
     IF ~CarryPass /\ x.kept > 0   \* the kept bytes go to the reader first, in the call
       THEN LET k == x.kept IN Step({Ext(g, w) : w \in BodyIn([x EXCEPT !.kept = 0, !.rbr = @ - k], k)})
     ELSE IF ~CarryPass /\ x.ow THEN Step({Ext(g, w) : w \in Deliver(x)})   \* then an owed on_complete
     ELSE
     Step({Ext(g, IF CarryPass /\ (c.kept > 0 \/ c.ow) THEN [x EXCEPT !.carry = TRUE]   \* the carry pass feeds them
                  ELSE IF NoRead(c) THEN x
                  ELSE IF CarryPass /\ Tls /\ (Model = "C" \/ c.eng > 0)
                    THEN [x EXCEPT !.carry = TRUE]       \* held body input: the carry pass reads it
                  ELSE IF Tls /\ c.eng > 0 /\ Model = "C" /\ c.rq = <<>> THEN [x EXCEPT !.fr = "drive"]
                  ELSE IF Model = "C" /\ c.rq = <<>> THEN [x EXCEPT !.rq = <<c.gen>>] ELSE x)})
ExtStream(g) ==
  /\ Callable /\ May(g) /\ c.st \in {"SUSP", "BODY"} /\ c.resp # "ended" /\ ~c.tf
  /\ Step({Ext(g, Resp(c, r)) : r \in IF c.resp = "none" THEN {"open", "ended"} ELSE {"ended"}})

(* The call from outside any frame, through request g's pointer. "main" refuses it (no step: -1,
 * nothing changed); "noframe" accepts it and ends the keep-alive of whatever request the slot now
 * handles, promising no reuse after request g, which may already have happened. *)
ExtEnd(g) ==
  /\ Callable /\ EndApi = "noframe" /\ May(g) /\ c.st # "CLOSED"
  /\ Step({TagIf([Ext(g, c) EXCEPT !.keep = FALSE, !.eg = @ \cup {g}], g < c.gen, "reused_after_end")})

BodyTimeout ==
  /\ Running /\ c.st = "BODY"
  /\ LET x == [c EXCEPT !.keep = FALSE, !.died = TRUE] IN
     IF c.resp = "none" THEN Step({EndConn(x)})
     ELSE Step(Drive([x EXCEPT !.disc = TRUE]))
BodyError ==
  /\ Running /\ c.st = "BODY" /\ c.rem > 0 /\ Avail(c) > 0 /\ (Model = "R" \/ c.rq # <<>>)
  /\ LET x == [c EXCEPT !.keep = FALSE, !.died = TRUE, !.rq = IF @ = <<>> THEN @ ELSE Tail(@)] IN
     Step({EndConn(x)} \cup Drive(x) \cup (IF Stream(c) THEN Suspend(x, "error") ELSE {}))
Die ==
  /\ Running /\ c.st # "CLOSED"
  \* Completion: a peer's end and the sweep's cancel both arrive as the completion of something posted.
  /\ (Model = "C" /\ c.st = "SENDING") => (c.rq # <<>> \/ c.sg # 0 \/ Backstop)
  /\ Step({[Closed(c) EXCEPT !.died = TRUE]})

(* An application setter on the response the slot holds, from wherever a pointer to it may be held
 * (a frame, a suspension's token, a kept pointer): any time before the free ends, an
 * over-approximation the refusal has to hold against. *)
AppSet(k) ==
  /\ Commit # "off" /\ c.ph # "done" /\ ~Frozen
  /\ c' = IF c.com THEN Refuse(c, k) ELSE Accept(c, k)
  /\ UNCHANGED msg

(* The application's own kl_http_response_send, from a frame (the handler, a reader callback, an
 * on_resume) or from outside one (a kept pointer, a timer): on readiness it assembles the head and
 * writes it at once, so the response is committed there, whatever the connection does next (the
 * frame may still suspend, park or begin nothing). Enabled while the response is bound to the
 * request's wire (res_has_wire: from the head's dispatch until conn_keepalive_reset or the release).
 * A completion loop refuses it (kl_internal_http_comp_owns_output: one output driver per response), so its
 * commit points are the drive and the begins only. An over-approximation in when it may run, which
 * only adds commit points. "nomark" writes the head uncommitted. *)
AppSend ==
  /\ Commit # "off" /\ Model = "R" /\ c.ph # "done" /\ ~Frozen /\ ~c.com
  /\ c.st \in {"BODY", "SENDING", "SUSP", "DRAIN"} /\ c.disp[c.gen] > 0
  /\ c' = IF Commit = "nomark" THEN Tag(c, "handed_uncommitted") ELSE Mark(c)
  /\ UNCHANGED msg

(* The release ends the session: close_notify (tls->shutdown) unless the connection is marked
 * (ss: kl_internal_http_conn_tls_failed set tls_shutdown_sent; kl_internal_http_conn_release and the pool's teardown
 * call it only if never sent or still pending). Sent on a session whose write failed (the ghost fe)
 * it is the violation. "failnotify" ignores the mark; "failnomark" never sets it. *)
SendsNotify(x) == Tls /\ (~x.ss \/ SendFail = "notify")
Notify(x) == TagIf(x, SendsNotify(x) /\ x.fe, "notify_after_fail")

(* The application's own kl_http_response_send of a buffered or file response fails on its
 * transport: over TLS the session failed (or a WANT_WRITE spin gave up), whatever it took; over
 * plaintext part way. The response is committed and failed (res_send_failed: headers_sent and
 * stream_error; on TLS the connection is marked, kl_internal_http_conn_tls_failed), from a frame or from
 * outside one, while the response is bound to the wire, as AppSend. Readiness only: a completion
 * loop refuses the direct send, and its own driver closes on a failed encryption (no later send).
 * A failure of the driver's own send is Die (the connection ends; the release logs it FAILED).
 * Over TLS the connection is marked too (ss). "failnosticky" records nothing on the response: the
 * driver later resumes it on the failed session. "failnomark" leaves the connection unmarked. *)
AppSendFail ==
  /\ SendFail # "off" /\ Model = "R" /\ c.ph # "done" /\ ~Frozen /\ ~c.fe
  /\ c.st \in {"BODY", "SENDING", "SUSP", "DRAIN"} /\ c.disp[c.gen] > 0 /\ c.resp = "none"
  /\ c' = [Mark(c) EXCEPT !.fe = TRUE, !.tf = SendFail # "nosticky",
                          !.ss = @ \/ (Tls /\ SendFail # "nomark")]
  /\ UNCHANGED msg

(* The slot returns to the pool: kl_internal_http_server_conn_release's last call (a completion loop's
 * deferred release, from the last completion; on readiness the same call as the end's). Its access
 * log attempt finds the entry written (access_logged), then the lifetime ends. *)
Release ==
  /\ SlotReuse /\ Running /\ c.st = "CLOSED" /\ c.rq = <<>> /\ c.sg = 0 /\ c.cid = 1
  /\ Step({[Notify(LogLifetimeEnd(AgainLog(c))) EXCEPT !.st = "READING", !.cid = 2, !.gen = @ + 1, !.g2 = c.gen + 1, !.closing = FALSE, !.cm = 3, !.rem = 0,
                     !.cur = Len1, !.kept = 0, !.raw = 0, !.eng = 0, !.keep = FALSE, !.rbc = FALSE, !.rbr = 0,
                     !.ovr = FALSE, !.disc = FALSE, !.paused = FALSE, !.ow = FALSE, !.resp = "none", !.org = "none",
                     !.carry = FALSE,
                     \* kl_http_response_free, then kl_http_response_init: a fresh response lifetime
                     !.pc = c.com, !.com = FALSE, !.wasc = FALSE, !.cv = 0, !.cs = 0, !.fo = 0,
                     !.rel = 0, !.tk = 0, !.os = <<0, 0, 0>>,
                     !.pf = c.fe, !.fe = FALSE, !.tf = FALSE, !.ss = FALSE,
                     !.rq = IF Model = "C" THEN <<c.gen + 1>> ELSE <<>>]})
DrainBegin == Drain /\ Running /\ ~c.drn /\ Step({[c EXCEPT !.drn = TRUE]})
StopRun   == Teardown /\ Running /\ Step({[c EXCEPT !.ph = "stopped"]})
FreeBegin == c.ph = "stopped" /\ Callable /\ Step({[c EXCEPT !.ph = "cancel"]})
(* The rest of kl_http_server_free: kl_internal_http_conn_pool_end_sessions logs a committed response still in
 * flight (FAILED) while the request and the slot's buffers are allocated, before the event context
 * is freed; then the context free reclaims what is posted. A connection already ended was logged by
 * its release. *)
FreeLog(x) == IF x.st = "CLOSED" THEN x ELSE EndLog(x)
FreeEnd   == c.ph = "cancel" /\ Callable
             /\ Step({[Notify(FreeLog(c)) EXCEPT !.ph = "done", !.op = 0, !.rq = <<>>, !.sg = 0]})

Gens == 1..4
Next ==
  \/ ReadEvent \/ RecvDone \/ Redrive \/ Carry \/ SendProgress \/ SendDoneC
  \/ \E t \in 1..MaxSus : Resume(t)
  \/ CancelOp \/ FrameEnd \/ DrainBegin
  \/ \E g \in Gens : ExtSend(g) \/ ExtAwait(g) \/ ExtSuspend(g) \/ ExtResume(g) \/ ExtStream(g) \/ ExtEnd(g)
  \/ BodyTimeout \/ BodyError \/ Die \/ Release \/ StopRun \/ FreeBegin \/ FreeEnd
  \/ \E k \in {"cfg", "file"} : AppSet(k)
  \/ AppSend \/ AppSendFail
Spec == Init /\ [][Next]_vars

(* The sweep bounds READING_BODY (body deadline) and SENDING (idle timeout); both end the wait. A
 * suspension has no bound of KEEL's own (its op's deadline is optional): no liveness for it. *)
LeaveBody == BodyTimeout
Fair == WF_vars(LeaveBody) /\ WF_vars(Die /\ c.st \in {"SENDING", "DRAIN"}) /\ WF_vars(Redrive) /\ WF_vars(FrameEnd)
        /\ WF_vars(Carry)
FairSpec == Spec /\ Fair
(* Reuse progress: the loop delivers what is ready (a level-triggered readable or writable event, a
 * posted operation's completion) and returns from its frames. The peer and the sweeps get none, and
 * their ends of the connection (died) excuse it. *)
FairReuse == /\ WF_vars(Redrive) /\ WF_vars(FrameEnd) /\ WF_vars(SendProgress) /\ WF_vars(SendDoneC)
             /\ WF_vars(Carry)    \* the carry pass drives a marked, drivable connection (DispatchCarry)
             /\ WF_vars(ReadEvent /\ c.st = "READING") /\ WF_vars(RecvDone /\ c.st = "READING")
ReuseSpec == Spec /\ FairReuse

(* ---------------- properties ---------------- *)
TypeOK == /\ c.st \in {"READING", "BODY", "SENDING", "SUSP", "DRAIN", "CLOSED"}
          /\ c.cur + c.kept + c.raw + c.eng <= Top(c) /\ c.gen \in Gens /\ c.rem <= MaxBody + 1
(* Input and framing. *)
BodyStaysBody      == "body_as_head" \notin c.e            \* a head is parsed only from a head unit
NextStaysNext      == "next_in_body" \notin c.e            \* a request's body core takes only its body
BodyWhole          == "body_gap" \notin c.e              \* a body core is given its body without a gap
KeepOnce           == "keep_rewritten" \notin c.e        \* an ended keep-alive never comes back
NoReuseAfterEnd    == "reused_after_end" \notin c.e      \* a request whose end_keepalive returned 0 is
                                                         \* the connection's last: no reuse, no upgrade
NothingFedPastEnd  == "fed_past_end" \notin c.e          \* the parser is given nothing after its message's end
PlainNotParked     == ~(c.st = "BODY" /\ c.cm # 0 /\ msg.r[c.cm] = "plain" /\ PDone(c) /\ ~c.ow)
                                       \* a plain route never waits for a body it has had (but for
                                       \* its owed on_complete, while its read is paused)
NotifyOnce         == c.nt <= 1                          \* the reader's on_complete fires once
NoCompleteWhileStopped == "complete_while_stopped" \notin c.e   \* no on_complete after the on_data that stopped
OwedNotLost        == ~(c.st = "BODY" /\ c.ow /\ ~c.paused /\ c.fr = "none" /\ c.nest = 0 /\ ~(CarryPass /\ c.carry))
                                       \* an owed on_complete is delivered when the body is awaited unpaused
                                       \* (with CarryPass: or marked, and the carry pass delivers it)
NoInputLost        == "input_lost" \notin c.e              \* reuse never skips units of the next request
(* Reuse only from a valid terminal state. *)
ReuseFramed        == "unfinished" \notin c.e
NoEarlyHead        == "head_before_terminal" \notin c.e    \* no head is parsed under an unfinished request
(* Authority: what is made for one request acts on no other. *)
TokenOwn           == "token_foreign" \notin c.e
FrameOwn           == "frame_foreign" \notin c.e          \* a frame goes on only with its own request
DriveOnce          == "driven_twice" \notin c.e           \* a response is handed to the transport once
ReleaseOnce        == "released_twice" \notin c.e         \* a frame does not end a connection again
RecvOwn            == Len(c.rq) <= 1                      \* one buffer, one receive: never two requests' at once
SendOwn            == "send_foreign" \notin c.e
CallbackOwn        == "callback_foreign" \notin c.e
SlotOwn            == "callback_foreign_slot" \notin c.e
PendingOwns        == c.op # 0 => c.st = "SUSP"
(* Acquisition, a separate concern: new authority over the current request is taken only inside the
 * frame that handles it. Says nothing about when authority expires. *)
AcquireInFrame     == "acquired_outside" \notin c.e      \* a suspension (kl_http_server_free excepted)
WriteInFrame       == "written_outside" \notin c.e       \* a request writer
(* Exactly once. *)
OneDispatch        == \A g \in Gens : c.disp[g] <= 1
OneTerminal        == \A g \in Gens : c.ans[g] <= 1
OneHeadPerFrame    == c.fh <= 1                          \* a drive dispatches at most one request head
(* Teardown. *)
NoStartInFree      == "start_in_free" \notin c.e
NoStartAfterRun    == "start_after_run" \notin c.e

(* ReuseFramed, split by the path that left the request unfinished (c.org). *)
From_early            == "early" \notin c.e
From_leftover_suspend == "leftover_suspend" \notin c.e
From_fed_suspend      == "fed_suspend" \notin c.e
From_resumed_suspend  == "resumed_suspend" \notin c.e
From_ext_send         == "ext_send" \notin c.e
From_ext_suspend      == "ext_suspend" \notin c.e
From_async_answer     == "async_answer" \notin c.e
From_async_suspend    == "async_suspend" \notin c.e
From_error            == "error" \notin c.e

(* An eligible request (framing over, nothing over-read, a delimited answer, the client keeps the
 * connection) that is being sent leads to its successor, and a waiting connection reads what comes. *)
Excused  == c.died \/ c.drn \/ c.nest # 0 \/ c.ph # "run" \/ Frozen
Eligible == c.st = "SENDING" /\ c.want /\ c.rem = 0 /\ ~c.ovr /\ c.resp # "open" /\ c.kept + c.raw = 0
            /\ ~c.disc /\ c.op = 0 /\ c.cid = 1 /\ (Model = "R" \/ (c.sg # 0 /\ c.sf))
Reused(g) == c.gen > g
EligibleKept == \A g \in 1..2 : (Eligible /\ c.keep /\ c.gen = g) ~> (Reused(g) \/ Excused)
EligibleWant == \A g \in 1..2 : (Eligible /\ c.gen = g) ~> (Reused(g) \/ Excused)
NextRead == (c.st = "READING" /\ c.gen = 2 /\ c.cid = 1 /\ Avail(c) + c.eng > 0) ~> (c.disp[2] > 0 \/ Excused)

BodyEnds == (c.st = "BODY" /\ c.ph = "run") ~> (c.st # "BODY" \/ c.ph # "run" \/ Frozen)
SendEnds == (c.st = "SENDING" /\ c.ph = "run") ~> (c.st # "SENDING" \/ c.ph # "run" \/ Frozen)

(* The terminal send failure, within one response lifetime (Reuse and Release start a new one). *)
FailSticky       == c.fe => c.tf                               \* a failed send stays failed
FailCommitted    == c.tf => c.com                              \* and committed
FailNotDelivered == "failed_delivered" \notin c.e              \* never completed, never logged as sent
FailNoReuse      == "failed_reused" \notin c.e                 \* never followed by the next request
FailNoNotify     == "notify_after_fail" \notin c.e             \* no close_notify on the failed session
W_FailRetired    == ~(c.pf /\ c.cid = 2)                       \* failed, released, the slot reused

(* The access log (LogOn), within one response lifetime (Reuse and Release start a new one). *)
LogOnce             == "log_twice" \notin c.e                    \* at most one entry per response
LogCommitted        == "log_uncommitted" \notin c.e              \* only a committed response is logged
LogOkNotFailed      == "log_ok_failed" \notin c.e                \* COMPLETED never for a failed send
LogFailNotCompleted == "log_fail_completed" \notin c.e           \* FAILED never for a completed one
(* A committed response is logged by the time its lifetime ends (Reuse, Release) and by the time its
 * connection ends (the release) or the free is done. *)
LogAtEnd            == /\ "log_missed" \notin c.e
                       /\ (c.st = "CLOSED" \/ c.ph = "done") /\ c.com => c.lg >= 1
W_LogFailedSend  == ~(c.lo = "fail" /\ c.fe)                     \* a failed send logged FAILED
W_LogInFree      == ~(c.ph = "done" /\ c.lo = "fail" /\ c.st # "CLOSED")   \* logged by the free
W_LogDeferred    == ~(c.st = "CLOSED" /\ c.closing /\ c.lg = 1 /\ c.lo = "fail")   \* logged at the
                                                                \* first release, ops still posted
W_LogSecond      == ~(c.gen = 2 /\ c.lg = 1 /\ c.lo = "ok")        \* the next request's entry

(* Reachability witnesses: each is EXPECTED to be violated (the state exists). *)
(* The response commit, within one response lifetime (the boundaries: Reuse, kl_http_response_reset;
 * Release, kl_http_response_free then kl_http_response_init). *)
ConfigFrozen    == c.com => c.cv = c.cs                        \* (a) immutable once committed
CommitMonotone  == c.wasc => c.com                             \* (b) never uncommitted in a lifetime
OwnershipKept   == c.com => <<c.fo, c.rel, c.tk>> = c.os       \* (c) a refusal moves no descriptor
HandoffCommitted == "handed_uncommitted" \notin c.e            \* (d) a head written is committed
W_DirectSend    == ~(c.com /\ c.resp = "none" /\ c.st \in {"BODY", "SUSP"})   \* committed before its drive
W_CommitRefused == ~c.rf                                       \* a setter is refused
W_FreshAfterCommit == ~(c.pc /\ ~c.com /\ c.cv > 0)          \* the next lifetime takes a setter
W_Reuse         == c.gen < 2
W_ReuseBody     == ~(c.gen = 2 /\ msg.b[1] = 2)
W_ReuseChunked  == ~(c.gen = 2 /\ msg.k[1] = "chunked")
W_ReuseAsync    == ~(c.gen = 2 /\ msg.r[1] = "astream" /\ msg.b[1] = 2)
W_ReuseAfterSusp == ~(c.gen = 2 /\ Len(c.own) = 2 /\ c.own[2] = 1)
W_ReuseStreamed == ~(c.gen = 2 /\ c.disp[2] = 0 /\ c.e = {} /\ msg.r[1] = "stream" /\ msg.b[1] = 2)
W_SecondDone    == c.ans[2] = 0
W_HeldNext      == ~(c.gen = 2 /\ c.fr = "drive" /\ c.eng > 0)
W_CarriedNext   == ~(c.gen = 2 /\ c.carry /\ c.eng > 0)    \* the next request held, marked
W_CarryHead     == ~(c.gen = 2 /\ c.disp[2] > 0 /\ c.ch = 2) \* and dispatched by the carry pass
W_Kept          == ~(c.kept = 2)
W_KeptResumed   == ~(c.st = "SENDING" /\ c.org = "async_suspend" /\ c.kept = 0 /\ c.rem = 0)
W_Overrun       == ~(c.ovr /\ c.st = "DRAIN")
W_Discard       == ~(c.st = "SENDING" /\ c.disc)
W_LateToken     == ~(c.gen = 2 /\ c.work # {} /\ c.op = 0)
W_SuspInSecond  == ~(c.st = "SUSP" /\ c.gen = 2)
W_RecvOffPhase  == ~(c.st \in {"SUSP", "SENDING"} /\ c.rq # <<>> /\ ~c.disc)
W_DoneStream    == ~(c.st = "SUSP" /\ c.resp = "ended" /\ c.sg = 0)
W_FreeSusp      == ~(c.ph = "cancel" /\ c.st = "SUSP" /\ c.op # 0)
W_FreeHeld      == ~(c.ph = "cancel" /\ c.st = "SUSP" /\ c.eng > 0)
W_FreeAnswered  == ~(c.ph = "cancel" /\ c.gen = 2)
(* Reuse, one witness per way a request may legitimately end (nothing violated, the next one read). *)
Again(m)        == c.e = {} /\ c.gen = 2 /\ c.disp[2] = 1 /\ c.cm = 2 /\ msg.r[1] \in m
W_AgainNoBody   == ~(Again({"plain"}) /\ msg.b[1] = 0)
W_AgainLength   == ~(Again({"plain"}) /\ msg.b[1] = 2 /\ msg.k[1] = "cl")
W_AgainChunked  == ~(Again({"plain"}) /\ msg.b[1] = 2 /\ msg.k[1] = "chunked")
W_AgainAsync    == ~(Again({"plain", "stream"}) /\ msg.b[1] = 2 /\ c.own = <<1>> /\ c.op = 0)
W_AgainStream   == ~(Again({"stream"}) /\ msg.b[1] = 2)
W_AgainHeld     == ~(Again({"plain"}) /\ c.hn)
W_AgainStreamed == ~(Again({"plain"}) /\ c.lr = "ended")
W_AgainAstream  == ~(Again({"astream"}) /\ msg.b[1] = 2)
(* Reuse with something outstanding: isolated in the first two (nothing is violated), and the state
 * the authority properties judge in the third. *)
W_OutWorkSafe   == ~(c.e = {} /\ c.gen = 2 /\ c.disp[2] = 1 /\ c.work # {} /\ c.st = "SENDING")
W_OutRecvSafe   == ~("recv_posted" \in c.e /\ c.e \subseteq {"recv_posted", "acquired_outside", "written_outside"} /\ c.gen = 2 /\ c.disp[2] = 1)
W_OutOp         == "op_pending" \notin c.e
W_OutSend       == "send_posted" \notin c.e
W_ReuseHead     == ~(c.gen = 2 /\ c.lr = "open")
W_DrainAnswered == ~(c.drn /\ c.ans[1] = 1 /\ c.keep = FALSE)
ReleaseTwiceLegit == ~("released_twice" \in c.e /\ c.want /\ c.resp # "open")
W_Nested        == c.nest = 0
W_NestedReuse   == ~(c.nest # 0 /\ c.gen > c.nest)
W_AnswerPending == ~(c.st = "BODY" /\ c.rem = 0 /\ c.nt = 1 /\ c.ans[c.gen] = 0)
W_AnswerLate    == ~(c.st = "BODY" /\ c.rem = 0 /\ c.nt = 1 /\ c.ovr)
W_SlotReused    == ~(c.cid = 2 /\ c.disp[c.gen] = 1)
W_SlotWaits     == ~(c.st = "CLOSED" /\ c.closing)
W_PausedBody    == ~(c.st = "BODY" /\ c.paused)
(* A feed that a reader callback stopped, the rest of the read kept: suspended, paused, answering. *)
W_StopSusp      == ~(c.st = "SUSP" /\ c.kept > 0 /\ c.org = "fed_suspend" /\ msg.k[c.cm] = "chunked")
W_StopPaused    == ~(c.st = "BODY" /\ c.paused /\ c.kept > 0 /\ c.cur > 1)
W_StopAnswered  == ~(c.st = "SENDING" /\ c.kept > 0 /\ ~c.keep)
W_OwedSusp      == ~(c.st = "SUSP" /\ c.ow)
W_OwedPaused    == ~(c.st = "BODY" /\ c.paused /\ c.ow)
W_Ended         == c.eg = {}                            \* the call is accepted somewhere
(* A request whose handler suspended before its body (keep-alive ended there) is resumed, reads its
 * body and is answered, and its connection ends although the client wanted keep-alive: the early
 * suspension's conservative end, as a reachability witness (the same shape as EligibleWant's limit
 * counterexample in MC_Limit_EligibleWant; MC_Limit_EligibleWant_Owed is its on_data shape). *)
W_SuspendedNotReused == ~(c.st = "CLOSED" /\ c.want /\ ~c.died /\ c.org = "async_suspend" /\ c.rem = 0 /\ c.resp = "ended" /\ c.gen = 1)
=============================================================================
