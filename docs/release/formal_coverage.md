# Formal verification coverage manifest

What Keel's assurance rests on, for every identified state machine and lifecycle, sorted so that each
statement sits in exactly one category:

1. **Verified properties**: checked by TLC over a TLA+ model, with the configs that check them.
2. **Tested properties**: held by unit, integration, end-to-end or fuzz suites, with no model.
3. **Assumptions**: what a model takes as given (a model assumption, or a cross-model
   assume-guarantee), with the code or the model that discharges it where there is one.
4. **Accepted limitations**: documented limits, each an entry of
   [limitations_and_deferrals.md](limitations_and_deferrals.md).
5. **Unverified behaviour**: behaviour neither a model nor a test establishes.

The authoritative per-config record is [coverage.tsv](../../verification/tla/coverage.tsv) (generated,
validated by `make check-tla-manifest`); waivers are in
[coverage-waivers.txt](../../verification/tla/coverage-waivers.txt); the gaps the models assume rather
than verify are in the TLA+ README, "Formal-coverage gaps". Reconciled on the 4.0.0-rc.2 candidate
(2026-12-22) against both ([rc_gate.md](rc_gate.md)); see "Reconciliation for a candidate" below.

## 1. Verified properties (TLC)

Config counts are from `coverage.tsv`, live configs only (tier `subset` or `full`; the `dropped`
tombstones, 36 rows, are not configs): total, of which in the subset tier, of which negative
controls, limits or witnesses, that is, an expected outcome other than `ok`. The nine models hold
616 configs (521 in the subset, 434 non-ok). Every property has non-vacuity evidence in its model: a
`MC_Buggy_*` control that violates it, or a witness. The full tier passed locally for the candidate
(616 configs, COMPLETE-PASS, on 2c5a9e40, whose specifications and configs are byte-identical to
the candidate's); the hosted full tier on the signed head is an RC gate.

| Model | Lifecycle | Properties checked by the passing configs | Configs (subset / non-ok) |
|-------|-----------|--------------------------------------------|---------------------------|
| [async_op](../../verification/tla/async_op/README.md) | `KlAsyncOp` suspension: suspend, complete, cancel, deadline sweep, hang-up, reuse across slots | ExactlyOneTerminalAtMost, NoStaleResume, NoUseAfterFree, NoAccessAfterRelease, NoOrphanSuspended, PendingOwnsLifecycle, SweepCancelsOnlyItsOwn, DeadlineBounded, ListSound, SentAtMostOnce, Progress, TypeOK | 20 (20 / 16) |
| [comp_conn](../../verification/tla/comp_conn/README.md) | a completion-axis server connection slot from acquire to release: receive and send posts, the carry's deferred receive, suspension, reuse, close, drain, linger, cancels, the idle close without a 408 | OpsAccounted, NoReleaseWithOp, NoPostWhileClosing, NoOrphanRead, NoStaleDispatch, CancelOnlyHasOp, DrainEndsIdle, DrivenOnCompletion, QuietCloseHoldsNothing, IdleNo408, IdleCloseHoldsNothing, PartialAnswered, WsHasOp, FinKeepsOutput, Ends, TypeOK | 43 (39 / 31) |
| [completion_retire](../../verification/tla/completion_retire/README.md) | posted completion operations on io_uring, IOCP and pollcomp (refinements of one core): cancel, neuter, retire, reclaim, loop close, fork child | CoreRefinement, RetireAtMostOnce, RetireOnTermination, ReclaimAfterRetire, NoUseAfterReclaim, NoReclaimWhileAccessible, NoStaleDispatch, NoStaleExec, NoStaleFlush, NoCancelBehindLiveSqe, NeutOnlyCancelled, IdentityAcrossReuse, ChildNoInterference, CloseEnds, CancelledRetires, CompletedRetires, and 18 more (see coverage.tsv) | 141 (127 / 93) |
| [dispatch_carry](../architecture/dispatch_carry.md) | one drive of held input per connection per loop iteration (TLS-held pipelined heads and body rests) | TurnBound, PerConnOrder, DispatchAuthority, DeferredToNextPass, SubsequentIteration, BodyInOrder, BodyServed, BufferedServed, BoundedWait, CountExact, DueCoversBuffered, NoStaleDrive, PausedNeverFed, Settles, TypeOK | 52 (47 / 37) |
| h2_linger (TLA+ README, "h2_linger") | the lingering half-close after an HTTP/2 session (and HTTP/1.1) ends | TailNotCut, AlertNotDropped, EndedAtMostOnce, NoCNAfterShut, NoLateCallback, NoReleaseWithOp, PendingReadinessOnly, Termination, TypeOK | 16 (16 / 12) |
| [http1_reuse](../../verification/tla/http1_reuse/README.md) | request identity on a kept-alive HTTP/1.1 connection: head to terminal, the frame authority, the response commit, the terminal send failure, exactly-once access log entries, keep-alive reuse | OneTerminal, OneDispatch, KeepOnce, ReuseFramed, NoReuseAfterEnd, NoInputLost, FrameOwn, WriteInFrame, TokenOwn, ConfigFrozen, CommitMonotone, OwnershipKept, HandoffCommitted, FailSticky, FailCommitted, FailNotDelivered, FailNoReuse, FailNoNotify, LogOnce, LogAtEnd, LogCommitted, LogOkNotFailed, LogFailNotCompleted, and 39 more (see coverage.tsv) | 211 (145 / 142) |
| [server_teardown](../../verification/tla/server_teardown/README.md) | stop, graceful drain and `kl_http_server_free` on both event models, each terminal callback (`on_cancel`, WebSocket `on_close`, HTTP/2 stream close) in its own step; the HTTP/2 stream response commit; the access log entry at teardown | TerminalAtMostOnce, TerminalsComplete, CallbacksWhileLoopAlive, NoSuspensionOutlivesCancel, NothingDeliveredInFree, StopEndsRun, RunStopsAtDeadline, DrainWaitsForClosing, FailureFinal, ConfigFrozen, CommitMonotone, OwnershipKept, HandoffCommitted, AccessLogOnce, AccessLogComplete, AccessLogCommitted, AccessLogRequestLive, and 6 more | 56 (56 / 42) |
| [slot_pool](../../verification/tla/slot_pool/README.md) | the `KlHttpConn` slot pool on the three accept drivers: free list, admission credits, listener pause and resume, slot identity across reuse | NoTwoTenants, FreeListSound, CreditBalance, AcquireFindsSlot, ReleasedAcquirable, NoStaleCompletion, NoStaleEventDispatch, StaleTokenNeverResolves, OutsideFrameRefused, CtxRefusesIdle, CtxRefusesReleased, NoCrossTenantRawWrite, PauseJustified, PausedResumes, FreeSlotClean, TypeOK | 50 (47 / 39) |
| [watcher_lifecycle](../../verification/tla/watcher_lifecycle/README.md) | `KlWatcher` deletion, quarantine until the outermost dispatch bracket, dispatch membership scan | NoDispatchAfterDel, NoStaleWatcherDispatch, NoUseAfterFree, QuarantineSound, DetachConfirmed, GDel, TypeOK | 27 (24 / 22) |

## 2. Tested properties (no model)

| Area | What the tests establish | Evidence |
|------|--------------------------|----------|
| Execution-transfer frame authority | install and restore of the frame on a hand-off thread, refusal on an unannotated thread, every ordering of two nested hand-offs | `test_http_async` (`async_exec.*`) |
| Watcher add/mod failure atomicity per backend | a refused add leaves no watcher; a refused mod or upsert keeps the previous registration | `test_watcher_failure`, `test_iouring_sqe_fail`, `test_watcher_aba`, `test_event_ctx` |
| Response header ownership and the field limit | which lines a response holds and who owns them; the 65th field refused | `test_http_response_headers`, `test_http2_response_headers` |
| A write on a released response | every head and body setter refuses a response its slot released, with no allocator call; a reset afterwards gives a whole response; a second free is harmless (`slot_pool`'s `MC_Witness_ResOnFreed` reaches the write; the refusal is not modelled; TLA+ README, "Formal-coverage gaps") | `test_http_response` (`response_released.*`) |
| HTTP/1.x begin that fails part way | the bytes on the wire (partial head, no second head) | `test_http_response_commit`, `test_http_stream_begin_suspended`, `test_stream_fail` |
| HTTP/2 server stream failure, abort and close notification | reset once, producer told once, abort refused after the body's end, `completed` 0 for a failed stream | `test_http2` (`h2_stream_error.*`, abort and close cases), nghttp2 `e2e_h2_stream_*` |
| WebSocket server connection | handshake, frames, ping, close handshake | `test_websocket`, `test_ws_server_close`, `test_websocket_split_frames`, `test_websocket_overflow`, `smoke_pollcomp_ws`; `fuzz_websocket` |
| WebSocket client | connect, frames, close, hostname failure | `test_websocket_client`, `test_websocket_client_peer`, `test_websocket_client_hostname_fail` |
| HTTP/1.1 async client | connect, Happy Eyeballs, deadline, streaming, pool, redirect, proxy | `test_http_client*`, `test_http_redirect`, `smoke_*_client` |
| HTTP/2 client and its session vtable | requests, interim responses, hostname failure | `test_http2_client`, `test_http2_client_vtable`, `test_http2_client_hostname_fail`, nghttp2 `test_client_interim`, `test_roundtrip` |
| Built-in DNS resolver | dual-family queries, retransmit, TCP fallback, cookies, truncation | `test_dns_resolver`, `test_dns_ns_select`, `smoke_dns`, the freestanding DNS harness (ASan, UBSan, LSan), lwIP `raw_dns_test`; `fuzz_dns` |
| Resolver cache decorator | the sync-completion sentinel, cancel on destroy | `test_resolver_cache`, `test_resolver_vtable` |
| `KlDatagram` | send queue, receive, confirmed-detachment close | `test_dgram_*`, `test_datagram_*`, `smoke_datagram`, `test_udp_cmsg`, lwIP `raw_datagram_test`; [datagram.md](../contracts/datagram.md) section 12 |
| `KlStream`, `KlListener`, `KlConnectOp` | facets, accept handoff, connect, close | `test_stream*`, `test_listener`, `test_connect_op`, `test_transport_public`, `test_completion_life`; [stream.md](../contracts/stream.md), "Conformance evidence" |
| Windows Named Pipes and anonymous pipes | client, listener, directional pairs | `test_pipe_stream` (IOCP, MinGW and MSVC), `test_anon_pipe` |
| Thread pool | submit, done queue, shutdown drain, stack size | `test_thread_pool` |
| `KlWakeup`, timers, `KlDrain` | signal, heap order, backpressure | `test_wakeup`, `test_timer`, `test_timeout`, `test_drain`, `test_http_client_backpressure` |
| Request body readers, chunked decoder, request parser | parsing, limits, multipart | `test_http_body_*`, `test_http_multipart_stream`, `test_http1_chunked`, `test_http1_parser*`; `fuzz_parser`, `fuzz_multipart` |
| Early-rejection drain and post-answer discard caps | the byte and time caps | `test_reject_drain`, `test_stream_termination`, `test_http_server_body_limit` |
| Suspended-connection hang-up detection | the fallback sweep and per-backend probes | `test_http_suspend_hangup`, `test_event_hangup` |
| TLS session | adapter write latch, close_notify, reset, peer certificate | `test_tls_integration`, `test_http_tls`, `test_tls_client_split`, `test_peer_cert`; `integrations/tls/*/tests/tls_e2e.c` |
| Compression and decompression streams, SSE | codec streams, gzip trailer, SSE framing | `test_compress*`, `test_decompress`, miniz `test_http_gzip_*`, `test_decompress_trailer`, `test_http_sse` |
| lwIP raw provider slot handles; UEFI providers (mock) | handle identity, connect cancel | lwIP `raw_*_test`, `lwip_loopback_test`; the UEFI mock harnesses |
| PROXY protocol parser, URL parser | stateless parsing | `test_proxy_protocol`, `test_url`; `fuzz_proxy`, `fuzz_url` |
| A request head refused at READING on the completion driver (a 400 for a head the parser refuses, a 431, a partial-head 408) | the answer is queued, then the connection drains or closes; a `Transfer-Encoding` that does not end in `chunked` is refused (`comp_conn` covers it by abstraction only; TLA+ README, "Formal-coverage gaps") | `test_http_split_request` (`te_*_is_refused_*`), `smoke_pollcomp` (431), `test_timeout` (partial-head 408), on the completion lanes |

## 3. Assumptions

| Assumption | Where it is stated | Discharged by |
|------------|--------------------|---------------|
| One execution context: no model has a hand-off thread; `async_op` and `http1_reuse` assume the hand-off is balanced and synchronized | TLA+ README, "Formal-coverage gaps" | the caller obligation in [async_lifecycle.md](../contracts/async_lifecycle.md) ("Threading"); tested in section 2 |
| The HTTP/2 stream reset-once and `eof_sent` boundaries, and that a session does not pull a body after the pull that answered its end | `server_teardown/README.md` ("HTTP/2 stream response commit") | the enforcing code it cites in `src/protocols/http2/http2_server.c`; tested in section 2 |
| No begin step during an HTTP/2 connection's release (`CbBody` has none) | `server_teardown/README.md` ("Not modelled") | the seal loop of `h2_streams_release_all` |
| The linger's stop is nondeterministic (no numeric cap) | TLA+ README, "h2_linger" ("Not modelled") | the caps tested in section 2 |
| The response configuration is one abstract value (immutability and ownership on refusal, not which lines it holds) | [streaming.md](../contracts/streaming.md) ("Header ownership") | tested in section 2 |
| `kl_event_del`'s provider requirement (confirmed detachment or suppression of late reports), per backend | `watcher_lifecycle/README.md` | each backend's delete path, mapped there |
| Cross-model: `comp_conn` consumes `completion_retire`'s guarantees; `slot_pool` consumes `comp_conn`'s G-SP1 to G-SP5 and `completion_retire`'s S4 and S6; `watcher_lifecycle` leaves posted connects to `completion_retire` | each model's README (assume-guarantee tables) | the providing model's configs |
| A completion provider's cancel invokes no callback and does not re-enter the context; a connect is the only operation posted on its handle | [invariants.md](../architecture/invariants.md) ("Provider assumptions") | the in-tree providers; `completion_retire` |
| A receive reports how its input ended per the `KL_COMP_READ` contract (a FIN as `ok` 1 with no bytes, a reset, error or cancel as `ok` 0); `comp_conn` takes it as given (A-M1-EOF) | `comp_conn/README.md` (assume-guarantee table) | each backend's normalisation and its tests, listed there; `test_completion_output` on the pollcomp, io_uring and IOCP lanes |
| A head refused at READING: `comp_conn` has no reject outcome for a READING receive (its timeout and dispatch-close stand in for it; the drain is `h2_linger`'s) | TLA+ README, "Formal-coverage gaps" | tested in section 2 |

## 4. Accepted limitations

Each is an entry of [limitations_and_deferrals.md](limitations_and_deferrals.md):

- an abandoned HTTP/2 response stream may stay open until its producer ends it or the connection
  closes ("HTTP/2 abandoned response stream");
- the watcher backend residuals: phantom success on poll, lwIP sockets, select(), pollcomp, lwIP raw
  and UEFI; kqueue caller breaches; io_uring deferred arms and fork child; IOCP idle re-arm ("Event
  backends and watchers");
- caller obligations not detected: an unmatched or cross-thread `transfer_out`, a pointer kept past
  its request, a `KlHttpServer` freed while `kl_async_*` calls remain ("Connection and lifecycle
  behaviour");
- a peer that resumes sending after the drain saw an empty queue may see an abortive close
  ("Connection and lifecycle behaviour").

## 5. Unverified behaviour

| Behaviour | Why it is unverified |
|-----------|----------------------|
| Suspended-connection hang-up detection on lwIP and UEFI | reasoned, not exercised ([suspended_hangup_detection.md](../architecture/suspended_hangup_detection.md), "Open questions") |
| Whether a real nghttp2 session reports a clean close before a reset the server submitted | the mock session reproduces the order; a real session was not shown to (TLA+ README, "Formal-coverage gaps") |
| UEFI execution under QEMU/OVMF for 4.0 | local only and not re-run ([qualification_matrix.md](qualification_matrix.md)) |
| Runtime behaviour on FreeBSD, OpenBSD and NetBSD, and of Cosmopolitan binaries on macOS and Windows hosts | never run ([qualification_matrix.md](qualification_matrix.md), "Platform categories") |

## Reconciliation for a candidate

After 4.0.0-rc.2 (recorded 2026-12-24): the hosted full tier passed on the signed head 3e4a8a64
(`release/4.0.0-rc.2` push 51089815059, pull request 51089861316, and again on main). The
documentation corrections on main since rc.2 changed two modelled headers in comments only
(`include/keel/http_server.h` for `completion_retire`, `include/keel/event.h` for
`watcher_lifecycle`); each re-record carries its correspondence note, no specification or config
changed, and the hosted full tier passed again on main 3c14c97e. `tls.h` and `stream.h`, corrected
after that, are not modelled files. The live count stays 616.

Done on 4.0.0-rc.2: the corrections change modelled files, and each changed file carries its
correspondence note (the re-records of 0cb64f7c; `check-tla-sync` passes). `comp_conn` gained the
client's reset as an action and the property `FinKeepsOutput` with two controls and a witness
(485a8e06), so the live count is 616 (521 in the subset, 434 non-ok); `coverage.tsv` records them.
The README's gap table gained one row, a head refused at READING on the completion driver, placed
here in sections 2 and 3; A-M1-EOF, the end-of-input assumption `comp_conn` takes, is in section 3.
No live `MC_Defect_*` config remains. `check-tla-sync` and `check-tla-manifest` pass on the
candidate (34a85fde) and the full tier passed on 2c5a9e40, whose specifications and configs are
the candidate's byte for byte.

Done on 4.0.0-rc.1: the candidate changes no model, config, modelled file or record, so
`coverage.tsv` and the gap table are those of main b3e909f0. The per-model counts above were
corrected to live configs (they had counted the dropped tombstones of `completion_retire`,
`http1_reuse` and `slot_pool`, and `http1_reuse`'s passing properties beyond the 23 listed are
39); every property listed in section 1 is checked by a passing config of its model; each gap of
the README's table is in exactly one section here (the hand-off frame authority in 3 and 2, the
released-response write in 2, the HTTP/2 stream failure, abort and completion rows in 2 and 3, no
begin during release in 3, the real nghttp2 close order in 5); no live `MC_Defect_*` config
remains. `check-tla-sync`, `check-tla-manifest` and the full tier pass on the candidate.

The procedure, for each candidate:

- `make check-tla-sync` and `make check-tla-manifest` pass on the candidate, and every modelled file
  changed since the recorded base carries a correspondence note (the model-sync policy in the TLA+
  README, "Keeping a model in sync").
- The full tier ends COMPLETE-PASS on the candidate (a dispatch of `tla.yml` with tier `full` on the
  candidate commit).
- This page and the TLA+ README's gap table agree: an item that gained or lost a model moves between
  sections, and a new limitation has its register entry.
