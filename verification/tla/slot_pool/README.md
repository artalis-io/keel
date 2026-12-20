# slot_pool: the HTTP server's connection slot pool

[`SlotPool.tla`](SlotPool.tla) models the pre-allocated pool of `KlHttpConn` slots of the HTTP server:
the free list, the admission credits the accept listener reserves against it, the listener's pause
when the pool is full and its resume when a slot frees, a slot's identity across reuse (its release
generation `comp_gen`, and the server-wide suspension generation a `KlAsyncToken` carries), and what a
holder of a reference to a slot can still reach once the request it was taken for has ended: through
a token, through the request pointer's `_server_ctx`, through the frame authority, or through no check
at all. It covers several slots and several connections in turn, on the three accept drivers:

| `Model` | Driver | Code |
| --- | --- | --- |
| `"R"` | readiness: `KlListener` with a window of 1, the batch's `event_gen` check | `server_accept_*` (http_server.c:232-296), the dispatch loop (:771-891) |
| `"C"` | completion with the counted listener (io_uring, IOCP, pollcomp): window 1, or 2 for IOCP's AcceptEx backlog | `comp_accept_*`, `comp_on_accept`, `comp_setup_accepted` (completion_http_server.c:1084-1257) |
| `"A"` | the autonomous completion accept (EFI, lwIP raw): no listener, no credits, a full pool drops the connection | `comp_on_accept` (:1246-1256), `comp_setup_accepted` (:1087-1094) |

It builds on [`comp_conn`](../comp_conn/README.md) (M3) and [`completion_retire`](../completion_retire/README.md)
(M1). A slot's per-connection completion lifecycle is **not** modelled again: its posted ops are a set
of the tenants that posted them, and what comp_conn proves of them (G-SP1 to G-SP5) is consumed as
assumptions (see [Assume-guarantee](#assume-guarantee)). Every line number below is at `1ea68028` unless its section names another tree.

## Structure

One module, one variable `w` (a record; the actions compose as functions on it):

| Field | Code |
| --- | --- |
| `st[s]` | the slot: `free` (on the free list, `KL_HTTP_CONN_CLOSED`), `idle` (a connection waiting for its next head: READING, TLS_HANDSHAKE, PROXY_HEADER), `busy` (a request in progress outside its frames: READING_BODY, SENDING), `susp` (SUSPENDED), `closing` (`comp_closing`: a release waiting for its last completion) |
| `fl` | `pool->free_list` through `next_free`, a LIFO (push at `kl_internal_http_conn_release` :367-368, pop at `kl_internal_http_conn_acquire` :178-179) |
| `ops[s]` | `comp_ops`, as the set of tenants whose posted op is outstanding (so a stale completion is visible) |
| `cgen[s]` | `comp_gen` (http_connection.c:347) |
| `ctx[s]` | `req._server_ctx` set (http_connection.c:518 sets it; :215, :366, :1681 clear it) |
| `agen[s]`, `gl` | `conn->async_gen` of the pending suspension, `s->async_gen_last` (async.c:405-414) |
| `lst`, `why`, `inf`, `cr`, `lease[s]` | `KlListener` state (`LISTENING`/`PAUSED`), the cause of a pause, `inflight`, `pool->free_credits`, `c->slot_lease` |
| `af` | C: a post of an accept fails now (`comp_accept_arm` returns `KL_LISTENER_ARM_RETRY`) |
| `ev`, `lev` | R: the batch: each connection event with the `comp_gen` captured at the wait, and the listen fd's event |
| `hold[h]` | a holder outside the frames (a done_fn, a timer, a watcher, `on_deadline`, a global): nothing, a copied token, or a kept request pointer |
| `own[s]`, `psid[s]`, `ns`, `nt`, `seen` | ghosts: the slot's tenant and its current request number, the pending suspension's identity, counters, and the facts the properties read |

The actions and the code they stand for are in the spec's `Models:` block and action map. Each is one
step of the loop thread, atomic because the loop owns the pool; clients (`Connect`), time (the sweep's
`TimeoutRelease`), the provider (`CompDeliver`, `AcceptC`, `AcceptFailC`), a transient post failure
(`ArmFailOn`/`Off`) and the holders (`HolderTok`, `HolderRaw`, `FrameUse`) interleave anywhere the code
allows. `Bugs = {}` is the code at `74654daf`.

## Properties

| Property | Kind | Meaning | Control (fails for it) | Witness |
| --- | --- | --- | --- | --- |
| `TypeOK` | invariant | types | | |
| `FreeListSound` | invariant | the free list holds each free slot exactly once and nothing else | `MC_Buggy_SweepNoClosedSkip` | `MC_Witness_SlotReused` |
| `NoTwoTenants` | invariant | no acquire hands out a slot a tenant still holds | `MC_Buggy_SweepDoubleTenant` | `MC_Witness_SlotReused` |
| `CreditBalance` | invariant | the cap: free credits + credits reserved by posted accepts + leases = capacity; a slot holds a lease exactly while it is not free | `MC_Buggy_RetryKeepsCredit` | `MC_Witness_PausedAtCap` |
| `AcquireFindsSlot` | invariant | an accept made against a credit always finds a free slot (no accept-and-drop on R and C) | `MC_Buggy_ReserveIgnoresCredit` | |
| `FreeSlotClean` | invariant | a free slot holds no op, no suspension, no request (`_server_ctx` NULL), no lease: G-SP3 plus the pool's own part | `MC_Buggy_NoCtxClear` | |
| `StaleTokenNeverResolves` | invariant | a token `async_lookup` would accept names the suspension pending on its slot: never an earlier suspension of that slot, its tenant or an earlier tenant | `MC_Buggy_TokenNoGen` (across tenants), `MC_Buggy_TokenCompGen` (within one connection) | `MC_Witness_TokenRefusedAfterReuse` |
| `NoStaleEventDispatch` | invariant | R: no event captured before its slot was released reaches the slot afterwards | `MC_Buggy_NoEventGen` | `MC_Witness_StaleEventSkipped` |
| `NoStaleCompletion` | invariant | C, A: no completion of an op posted by an earlier tenant reaches the slot | `MC_Buggy_ReleaseIgnoresOps` | `MC_Witness_ClosingDeferred` |
| `PauseJustified` | invariant | a paused listener has no credit, unless a post failed for the moment (completion) | `MC_Buggy_ReleaseNoNotify` | `MC_Witness_PausedAtCap`, `MC_Witness_RetryPause` |
| `CtxRefusesReleased` | invariant | no `_server_ctx`-guarded call through a kept request pointer acts on a free slot | `MC_Buggy_NoCtxClearUse` | `MC_Witness_CtxRefused` |
| `CtxRefusesIdle` | invariant | no `_server_ctx`-guarded call through a kept request pointer acts on a connection between two requests | `MC_Buggy_KeepAliveKeepsCtx` | `MC_Witness_CtxRefusedIdle` |
| `OutsideFrameRefused` | invariant | no request writer acts through a pointer used outside every driving frame | `MC_Buggy_NoFrameCheck` | `MC_Witness_FrameRefused` |
| `NoCrossTenantRawWrite` | invariant | **the caller obligation restated, not a derived result**: no use of a kept pointer reaches its slot after its request ended: a later request in progress (`busy` or `susp`), of its own connection or of the slot's next one. Between two requests a kept response is unbound from the wire on every model, so a send there is refused, a lost write (`resIdleRefused`, see the consequences below), not a cross-tenant write. It holds in the configs that assume the obligation because those configs drop the pointer | none: it holds only by the obligation; `MC_Limit_RawPointerKept`, `MC_Limit_RawPointerKept_C` show it fails without | `MC_Witness_CtxABA`, `_FrameABA`, `_ResABA`, `_KeepAliveABA`, `_TenantABA` |
| `ReleasedAcquirable` | temporal | a free slot is eventually taken, or offered: the listener is LISTENING with an accept posted (`FairSpec`) | `MC_Buggy_ReleaseNoNotifyAcq`; Limit below | |
| `PausedResumes` | temporal | a paused listener eventually listens again (`FairSpec`) | `MC_Buggy_ReleaseNoNotifyLive`; Limits below | |

The witnesses' invariants (`W_*`) are expected to fail: the situation is reachable. Each control's and
witness's trace check names steps of its counterexample (its `\* trace:` line); its comment line says
what it shows.

## The _server_ctx limitation

**What a request pointer can tell.** `KlHttpRequest` is embedded in its pooled slot (`c->req`), so a
`KlHttpRequest *` (and the `KlHttpConn *` behind it, and `kl_http_conn_response(c)`, `&c->res`) has a
fixed address for the life of the pool: the pointer a holder kept is bit for bit the pointer of
whatever request the slot serves later. `req._server_ctx` (include/keel/http_request.h:92, read by
`kl_http_request_conn`, :119) is the only per-request state behind it, and it is a flag, "a request is
in progress on this slot", not an identity:

| Where | What happens to `_server_ctx` |
| --- | --- |
| `conn_init_response` (http_connection.c:518) | **set** to the slot, at the start of every request, the first one of a new tenant included |
| `kl_internal_http_conn_release` (http_connection.c:366) | cleared: the slot goes back to the free list |
| `kl_internal_http_conn_acquire` (http_connection.c:215) | cleared (`memset(&c->req)`) |
| `conn_keepalive_reset` (http_connection.c:1681) | cleared between two requests of a kept-alive connection |
| the head re-parse (http_connection.c:1407, :1485; completion_http_server.c:915) | cleared |

So it refuses a kept pointer only in the window in which the slot holds no request: released
(`CtxRefusesReleased`, control `MC_Buggy_NoCtxClearUse`), or between two requests (`CtxRefusesIdle`,
control `MC_Buggy_KeepAliveKeepsCtx`, which removes the keep-alive reset's clear). It is set again by the slot's next request, and from then on the stale pointer
and the new request's pointer are the same value with the same `_server_ctx`. **That is the ABA
case**: the guard reads A (set), B (cleared at the release), A again (set by the next tenant's
request), and cannot tell the first A from the second. It is not only a reuse case: the same happens
between two requests of one kept-alive connection (`MC_Witness_KeepAliveABA`). No check on the pointer
can distinguish them, since the pointer carries no generation. `comp_gen` changes at every release but
is internal: no request API reads it, and it would not separate two requests of one connection either.

**Which API is protected by what** (at `74654daf`):

| Protection | APIs | What a stale holder meets |
| --- | --- | --- |
| **The generation** (the token; the check reads only the KEEL-owned slot) | `kl_async_complete` (async.c:474), `kl_async_cancel` (:683), `kl_async_conn` (:689), all through `async_lookup` (:319-326: `t.server == s`, `t.slot` in range, `c->async_op` set and `c->async_gen == t.gen`); the generation is `++async_gen_last` per suspension, never 0, never reused (:405-406) | refused (-1, NULL) once its suspension ended, whatever the slot does afterwards: released, reused, suspended again by its own or by a later tenant. Model: `StaleTokenNeverResolves` holds in every main config, with the caller obligation kept or dropped; `MC_Witness_TokenRefusedAfterReuse` |
| **`_server_ctx` only** (callable outside frames by design) | `kl_http_request_pause_body` (http_server_core.c:1307), `kl_http_request_resume_body` (:1318), `kl_http_request_peer_cred`, `_peer_label`, `_peer_sockaddr`, `_peer_addr`, `_peer_cert` (http_server.c:142-195), and `kl_http_request_conn` itself (http_request.h:119) | refused while the slot holds no request (`CtxRefusesReleased`, `MC_Witness_CtxRefused`; `CtxRefusesIdle`, `MC_Witness_CtxRefusedIdle`); **accepted for any later request of the slot**: the next tenant's body is paused or resumed, the next client's address or certificate is read (`MC_Witness_CtxABA`) |
| **`_server_ctx` and the frame authority** | `kl_http_request_await_body` (http_server_core.c:1438), `kl_http_request_send_response` (:1467), both through `request_handling_conn` (:1407-1410: `kl_http_conn_in_driving_frame`, then the state), and `kl_http_request_end_keepalive` (:1479) | refused outside every frame that drives the slot (`OutsideFrameRefused`, `MC_Witness_FrameRefused`): a timer, a watcher or a done_fn cannot use a kept pointer here. Inside a frame driving the slot's later request (its handler or a body reader reading a global it kept) the pointer is that request's pointer and the call is accepted (`MC_Witness_FrameABA`) |
| `kl_async_suspend(s, conn, ...)` (async.c:375) | pool membership, the state and the frame authority, on a raw `KlHttpConn *`: no generation | the same as the line above: refused outside a driving frame; inside one, the kept pointer is the current tenant's connection |
| **Neither: the caller obligation only** | `kl_http_conn_response` / `_const` (http_connection.c:225-231), `kl_http_conn_peer_addr` (:221), every `kl_http_response_*` writer on that pointer, `kl_http_response_send` (http_response.c:635) included; the inline request readers (`kl_http_request_header`, `_param`, the fields); `kl_async_suspended(s, conn)` (async.c:694: the slot's current state); `kl_http_cors_middleware` (http_cors.c:83), `kl_http_router_run_middleware` (http_router.c:223), `_run_post_middleware`, `kl_http_router_dispatch_synthetic` (:303), the body-reader factories `kl_http_body_reader_buffer` (http_body_reader_buffer.c:62) and `kl_http_body_reader_multipart` (http_body_reader_multipart.c:730), all called on a kept request or response; a kept `KlHttpSse` (`kl_http_sse_begin`, http_sse.c:5) or `KlHttpCompressStream` (`kl_http_compress_stream_begin`, http_compress.c:233) handle, which writes through the response's stream writers | accepted always: a write lands on whatever response the slot holds now, the next tenant's included (`MC_Witness_ResABA`, `MC_Witness_TenantABA`). The stream writers (and the SSE and compression handles over them) are sealed between requests (`stream_ended`, http_connection.c:1672, and `kl_http_response_free` at the release) and answer CLOSED there, until the next request begins a stream. A buffered response is not sealed, but between two requests it is unbound from the wire (hardened): `kl_http_response_reset` keeps its `conn_fd`, `tls` and `ctx`, and `conn_keepalive_reset` then sets `conn_fd` invalid and `tls` NULL until the next request's `conn_init_response` binds it again, so a kept pointer's `kl_http_response_send` there is refused on readiness too (`res_has_wire`), as a completion-driven slot already refused it (`kl_internal_http_comp_owns_output`), and the buffered write is reset by the next request: a lost write. Before the hardening the readiness send wrote a whole response onto the idle connection; the model now records the send as refused on every model (`MC_Witness_ResIdleRefused`). A buffered writer on a released slot's response is refused: each head and body setter checks `kl_internal_http_response_released` (http_response_internal.h) first, and `kl_http_response_send` has no write target there; see [Production finding](#production-finding) (hardened) |

**The caller obligation** that closes the last two rows is include/keel/async.h:129-135 (outside a frame
the request's storage is used only through `kl_async_conn(token)`, while that token is pending, and the
pointer must not be kept), :200 ("A KlHttpConn pointer kept past its request names a slot that may
already serve another client") and :251-252 (`on_cancel` must not write the response).

**What the model shows.** `hold[h]` is work outside the frames that keeps either a token or a pointer.
With `CallerObligation = TRUE` a kept pointer is dropped when its request ends (the obligation);
with `FALSE` it may be used at any later time, from outside every frame (`HolderRaw`) or from a frame
of the slot's later request (`FrameUse`), through each of the three kinds of call.

- Kept obligation (`MC_R_Safety`, `MC_C_Safety`, `MC_C2_Safety`, `MC_A_Safety`, `MC_R_Slots3`): every
  property holds, `NoCrossTenantRawWrite` included.
- Dropped obligation (`MC_R_NoObligation`, `MC_C_NoObligation`): every property **except**
  `NoCrossTenantRawWrite` still holds. In particular token paths stay safe
  (`StaleTokenNeverResolves`), `_server_ctx` still refuses a free slot (`CtxRefusesReleased`), and the
  writers still refuse a call from outside a frame (`OutsideFrameRefused`).
- `MC_Limit_RawPointerKept` (readiness) and `MC_Limit_RawPointerKept_C` (completion) fail
  `NoCrossTenantRawWrite`: the stated limitation, now only through a later request in progress on
  every model (between requests the send is refused, see below). TLC's shortest traces are within one
  kept-alive connection (request 2 is in progress when request 1's pointer is used); the
  same across tenants is `MC_Witness_TenantABA` (trace `Hangup`, `DispatchListen`, `HolderRaw`: a
  suspended request's pointer kept, the client hung up, the slot released and taken by the next
  client, whose request is in progress when the kept pointer is used). They are Limits, not defects:
  the property is the caller's to keep.
- What a use reaches depends on when it lands. These are the consequences of breaking the caller
  obligation:
  - while a later request is in progress, that request (`crossRaw`): its body paused or resumed, its
    response written, its peer read;
  - between two requests of a kept-alive connection, the response the connection keeps for its next
    request, unbound from the wire: `conn_keepalive_reset` sets its `conn_fd` invalid and `tls` NULL
    (http_connection.c:1678-1679 at 309cc233; `kl_http_response_reset` alone keeps them) until the
    next request's `conn_init_response` binds it again (:526-527). So `kl_http_response_send` is
    refused on readiness (`res_has_wire`, http_response.c:430 at 1ea68028, read at :683) and writes nothing, as on
    completion, where it was always refused (`kl_internal_http_comp_owns_output`, :674); the buffered write is
    reset by the next request: a lost write (`resIdleRefused`, every model; `MC_Witness_ResIdleRefused`
    reaches it on readiness). It is not a `crossRaw`. Before this hardening the readiness send wrote a
    whole response onto the idle connection, which the client read as the answer to its next request,
    and the model recorded it so (`crossRaw` and the dropped witness `MC_Witness_ResIdleDelivered`). The
    attempt is still possible; its consequence is a refused, lost write. Tests:
    `test_stream_termination` (`a_stale_send_between_requests_writes_nothing`,
    `a_stale_send_between_tls_requests_writes_nothing`);
  - on a free slot, or on its next tenant before that tenant's first request, the response the release
    freed: a buffered write there is the [production finding](#production-finding)
    (`MC_Witness_ResOnFreed`), now refused (`kl_internal_http_response_released`): a lost write.
- The witnesses separate the cases: `MC_Witness_CtxRefused` and `MC_Witness_CtxRefusedIdle` (the
  windows in which `_server_ctx` does refuse: released, between requests), `MC_Witness_CtxABA` (it accepts a later request), `MC_Witness_FrameABA` (the frame authority
  accepts it inside the later request's frame), `MC_Witness_ResABA` (no check at all),
  `MC_Witness_KeepAliveABA` (one connection, its next request), `MC_Witness_TenantABA` (the slot's next
  client), `MC_Witness_ResIdleRefused` (a response sent between two requests of a kept-alive
  connection is refused: a lost write),
  `MC_Witness_ResOnFreed` (a response write attempted after the release freed the response; production
  now refuses it).

Controls for the checks that do refuse: `MC_Buggy_NoCtxClear` / `MC_Buggy_NoCtxClearUse` (the
release no longer clears `_server_ctx`: a free slot names a request, `FreeSlotClean`, and a guarded call
acts on it, `CtxRefusesReleased`), `MC_Buggy_KeepAliveKeepsCtx` (the keep-alive reset no longer clears
it: a guarded call acts between requests, `CtxRefusesIdle`) and `MC_Buggy_NoFrameCheck`
(`request_handling_conn` without the frame check: `OutsideFrameRefused`).

**Native evidence of the generation side** (not rerun for this model): `async_identity.*` in
`tests/protocols/http/test_http_async.c` (stale complete and cancel after op reuse, duplicate
terminals, tokens after teardown), named in [async_op](../async_op/README.md#configs). There is no
native test of a kept pointer reaching a later request: it is the documented misuse.

## Liveness

Both results are conditional. The assumptions, each on its own:

| Assumption | Formula | Why | Limit (what fails without it) |
| --- | --- | --- | --- |
| the loop runs: a batch is taken and dispatched | `LoopFair` (weak) | `kl_http_server_run` keeps ticking | `MC_Limit_LoopStops` (`PausedResumes`) |
| completion (C, A): every slot taken is eventually given back | `EndFair` (strong) | **A-SP4** = comp_conn G-SP4 (`Ends`, `DrainEndsIdle`), itself conditional on comp_conn's four assumptions. comp_conn models the completion driver only | `MC_Limit_SlotsHeld_C` (`PausedResumes`) |
| readiness (R): every slot taken is eventually given back | `EndFair` (strong: the sweep runs only between batches, so the end is enabled intermittently) | **A-R-END**, a separate assumption that no model discharges. The readiness sweep (`kl_internal_http_server_sweep_conn_timeouts` with `completion_loop = 0`, run every iteration after the batch, http_server.c:1023) ends a connection whose read, header or body deadline passed (http_server_core.c:1053-1071): a 408 and the answer's drain, which ends at its own deadline (:943 onwards; h2_linger's `Termination`), or a release (:1149). A suspended connection is exempt (:928-929) and ends by the application (`kl_async_complete` / `kl_async_cancel`), its deadline (`kl_internal_async_sweep_deadlines`, http_server.c:1026; async_op's `Progress`, given a deadline) or the hang-up (`async_on_hangup`, async.c:281; `kl_internal_async_hup_sweep_run`, :150; under the `suspended_hangup` policy). A suspension with no deadline that the application never ends holds its slot, by the documented contract | `MC_Limit_SlotsHeld` (`PausedResumes`): it serves this assumption |
| the cancelled op of a closing slot completes | `RetireFair` (weak) | completion_retire L2 `CancelledRetires` through G-SP4 (comp_conn's `CancelFair`) | `MC_Limit_CancelNeverRetires` (`PausedResumes`) |
| a transient accept-post failure clears, and some sweep finds the post succeeding | `RetryFair`: weak on `ArmFailOff`, strong on `SweepNotify /\ ~af` | the failure is a moment's (no memory for the op, a full submission queue, the accept back-off); `kl_internal_http_server_sweep_conn_timeouts` notifies the listener every tick (http_server_core.c:905-909) | `MC_Limit_RetryNeverSucceeds` (`ReleasedAcquirable`) |

On readiness the listener's resume also assumes that re-arming the listen interest never fails: a
failed `server_accept_arm` (-1) makes `l_pump` close the listener for good (listener.c:171,
`l_begin_close`), which the model does not have (see [Not modelled](#not-modelled)).

There is **no** fairness for clients: none may ever connect, send or close. The Limit configs are
expected to fail; they are not passing liveness.

`MC_Hyp_C_ReleaseNoNotify` (ok, a variant, not the code): on a completion loop a release hook that did
not notify the listener would still let it resume, because the sweep notifies it every tick. On
readiness nothing else does (`MC_Buggy_ReleaseNoNotifyLive`, `MC_Buggy_ReleaseNoNotifyAcq`): there the
notify in `server_accept_release` (http_server.c:239) is the only resume.

## Configs

| Class | Configs | Expected |
| --- | --- | --- |
| the code at `74654daf`, safety, obligation kept | `MC_R_Safety`, `MC_C_Safety`, `MC_A_Safety`, `MC_R_Slots3` (subset); `MC_C2_Safety` (full) | ok, every safety property that applies |
| the code, safety, obligation dropped | `MC_R_NoObligation` (subset), `MC_C_NoObligation` (full) | ok, every property but `NoCrossTenantRawWrite` |
| liveness | `MC_Live_R`, `MC_Live_C` (subset); `MC_Live_C2` (full) | ok |
| the variant (not production) | `MC_Hyp_C_ReleaseNoNotify` | ok |
| controls | `MC_Buggy_*` (one mutation each) | the named property fails |
| limits | `MC_Limit_*` (the code, one assumption dropped; the raw-pointer ones: the caller obligation dropped) | the named property fails |
| witnesses | `MC_Witness_*` | the situation is reachable |

## Correspondence at 74654daf

Every file the `Models:` block names was reviewed against the spec at `4fa9e8be`, and the two that
changed since, `http_server.c` and `http_server_core.c`, again at `74654daf`. The notes are in
`model-sync.txt`; a re-recorded note keeps the one it replaces after "previously:". What changed:
route and middleware registration is refused once the run starts (`kl_internal_http_server_open_run` claims
the run with an atomic compare-and-swap of `run_started` and seals the router, where `server_run`
tested and set `run_started` before), and the completion loop's tick body moved, its statements and
their order unchanged, into `kl_internal_http_server_completion_tick`, which the hosted run calls directly and
the freestanding entry `kl_internal_http_server_run_completion_loop` calls after its first-tick claim. Neither
touches a slot, a credit, the listener, a generation or a request pointer, and the sweep still runs
once per completion tick, so the model is unchanged; only line numbers moved. The decisions that carry
the model:

| Source | Spec |
| --- | --- |
| `kl_internal_http_conn_pool_init` (http_connection.c:71-113): every slot on the free list, `free_credits = capacity` | `Init` (`fl`, `cr`) |
| `kl_internal_http_conn_acquire` (:175-218): pop the head, `active_count++`, `async_op = NULL` (:199), the request cleared (:215), the carry and completion fields reset (G-SP3) | `Acquire` |
| `kl_internal_http_server_conn_release` (http_server_core.c:831-867): the mark cleared; `comp_closing` returns (:838); `kl_internal_async_cancel_detached` (:844); `comp_ops > 0` defers and cancels (:846-850); the listener path: the slot back first, then the lease (:851-859) | `Release` |
| `kl_internal_http_conn_release` (http_connection.c:314-370): `comp_gen++` (:347), `async_op = NULL` (:361), `_server_ctx = NULL` (:366), pushed on the free list (:367-368) | `FreeSlot` |
| `kl_slot_lease_release` (listener.c:18-30) -> `server_accept_release` (http_server.c:236-240) / `comp_accept_release` (completion_http_server.c:1151-1156): `kl_internal_http_conn_pool_return_credit`, then `kl_listener_notify_slot_free` | `ReturnCredit` |
| `l_pump` (listener.c:114-179): `l_reserve`; no credit with nothing posted PAUSEs and disarms (:126-134); `KL_LISTENER_ARM_RETRY` returns the credit (:157) and with nothing posted PAUSEs (:161-169); else `inflight++` and arm | `Pump`, `PumpStep` |
| `kl_listener_notify_slot_free` (listener.c:292-297) | `Notify` |
| `l_on_accepted` (listener.c:236-256): `inflight--`, the lease to `on_accept`, then `l_pump`; `server_accept_on_accept` (http_server.c:267-296) and `comp_setup_accepted` (completion_http_server.c:1084-1094): a NULL acquire closes the fd and releases the lease | `AcceptCredit`, `DispatchListen`, `AcceptC` |
| `kl_listener_on_accept_failed` (listener.c:278-290) | `AcceptFailC` |
| the autonomous accept (completion_http_server.c:1246-1256): a zero lease; `comp_setup_accepted` drops the connection when the pool is full | `AcceptA` |
| the readiness batch (http_server.c:771-778: `event_gen[i] = ec->comp_gen` at the wait; :891: an event whose slot's `comp_gen` moved is skipped) | `Poll`, `DispatchConn` |
| `comp_on_read` / `comp_on_write` (completion_http_server.c:1306-1313, :1584-1590): `comp_ops--`; a closing slot is released by its last completion | `CompDeliverOp`, `Retire` |
| the sweep (http_server_core.c:894-1152): its per-tick notify (:905-909); CLOSED and SUSPENDED skipped (:925-929); a timed-out slot released | `SweepNotify`, `TimeoutRelease` |
| `kl_async_suspend` (async.c:375-430): refused unless the slot is one of the pool's, handling a request in a frame driving it, not closing and not pending; `gen = ++async_gen_last` skipping 0 (:405-406); the token (server, `pool_slot`, gen) | `Suspend` (in a frame outcome only) |
| `async_lookup` (async.c:319-326) for `kl_async_complete` / `_cancel` / `_conn` | `TokenMatch`, `HolderTok` |
| `conn_init_response` (http_connection.c:517-518) / `conn_keepalive_reset` (:1666-1678) | a frame outcome sets `ctx`; `KeepAlive` clears it |
| `request_handling_conn` (http_server_core.c:1407-1410), the `_server_ctx`-only APIs (:1307, :1318; http_server.c:142-195), the unchecked ones (`kl_http_conn_response`, http_connection.c:225; the `kl_http_response_*` setters check only `kl_internal_http_response_released`, which the model does not represent: `api` = `res` accepts every use, and `resOnFreed` records that a write was attempted on a freed response, which production refuses) | `RawFacts` (`api` = `frame`, `ctx`, `res`) |

### Guards and what enforces them

| Action | Guard (a transition the spec prohibits) | Enforced by, or assumed |
| --- | --- | --- |
| `TimeoutRelease` | never on a free slot | the sweep's CLOSED skip, http_server_core.c:925 (`MC_Buggy_SweepNoClosedSkip`, `MC_Buggy_SweepDoubleTenant`) |
| `DispatchConn` | an event of a released slot is not dispatched | the `event_gen` check, http_server.c:891 (`MC_Buggy_NoEventGen`) |
| `Release` | a slot with an op posted is not returned | http_server_core.c:846-850 (`MC_Buggy_ReleaseIgnoresOps`); G-SP1 |
| `Release` | a second release of a closing slot does nothing | :825 |
| `Release` | a suspension does not survive its slot | :831, then :361 (`async_op = NULL`); the acquire resets it again (:199). async_op's `MC_Buggy_ReleaseSkipsCancel` is the control of the cancel |
| `FreeSlot` | the request is gone with the slot | http_connection.c:366 (`MC_Buggy_NoCtxClear`, `_NoCtxClearUse`) |
| `ReturnCredit` | a returned credit resumes a paused listener | http_server.c:239, completion_http_server.c:1155 (`MC_Buggy_ReleaseNoNotify*`; on completion also the sweep, http_server_core.c:909) |
| `Pump` | no accept without a credit | `kl_internal_http_conn_pool_reserve` (http_connection.c:116-121) (`MC_Buggy_ReserveIgnoresCredit`) |
| `Pump` | a failed post returns its credit | listener.c:157 (`MC_Buggy_RetryKeepsCredit`) |
| `HolderTok` | a token resolves only its own suspension | the generation check, async.c:324, and the server-wide counter, :405 (`MC_Buggy_TokenNoGen`, `MC_Buggy_TokenCompGen`) |
| `HolderRaw` (`frame`) | no request writer from outside a frame | http_server_core.c:1410 (`MC_Buggy_NoFrameCheck`) |
| `HolderRaw` (`ctx`) | no guarded call on a slot without a request | http_connection.c:366 and the clears above |
| `ReturnCredit` order | the slot is back on the free list before its credit returns | http_server_core.c:851-859. **Not exercised:** a credit-backed accept the returned credit's pump posts completes in a later dispatch on every shipped backend (completions are queued and reaped by `kl_internal_comp_run`; readiness arms an interest), so the order matters only to an arm hook that completes inline, which `KlListener` allows (listener.h) and no shipped backend does; the model's release is one step |
| `CompDeliverOp`, `Retire` | a completion only for a posted op; a cancelled op still completes | **assumed**: completion_retire G1, G3 through comp_conn (G-SP1, G-SP2) |
| `Suspend` | only in a frame of the slot's current request; never on a free, closing or pending slot | async.c:375-401 (async_op's model and `async_identity.*`); here a suspension is only a frame's outcome |

## Assume-guarantee

Three kinds of evidence, kept apart: this model (safety at its bounds, liveness conditional on its
stated assumptions), the native tests named above (not rerun for this model), and code review (the
guard table). The model does not show that the C code implements the mechanism.

### What this model assumes

| # | Assumption | Discharged by (property, configs, on `74654daf`) | Used by |
| --- | --- | --- | --- |
| A-SP1 = comp_conn G-SP1 | a slot returns to the pool only when no op of its connection is outstanding; an earlier release waits for the last completion (`comp_closing`) | comp_conn `NoReleaseWithOp`: `MC_Main_Safety`, `MC_Main_Safety_Tls`, `MC_Main_Deep`, `MC_Main_Deep_Tls`; control `MC_Buggy_Site2FreesSlot`; witness `MC_Witness_ClosingWaits` | `Release` defers on `ops # {}`; `NoStaleCompletion`; `FreeSlotClean` |
| A-SP2 = comp_conn G-SP2 | no completion is dispatched to a slot on the free list | comp_conn `NoStaleDispatch` (same configs; control `MC_Buggy_ReleaseIgnoresOps`; witness `MC_Witness_SlotReused`) | `CompDeliverOp` delivers only a tenant's own op; `NoStaleCompletion` |
| A-SP3 = comp_conn G-SP3 | a released slot is clean: `comp_ops == 0`, not closing, no carry mark | comp_conn `FreeSlot`, `OpsAccounted` on the next tenant, `MC_Witness_SlotReused` | `FreeSlotClean` (its ops and closing part) |
| A-SP4 = comp_conn G-SP4 | completion only: every slot taken is eventually returned, conditionally | comp_conn `Ends` (`MC_Live_Ends`, `MC_Live_Ends_Tls`, `MC_Live_EndsDeep_Tls`), `DrainEndsIdle` (`MC_Live_DrainEndsIdle*`, `MC_Live_DrainDeep_Tls`), under its `LoopFair`, `CancelFair`, `TickFair`, `ResumeFair` (Limits `MC_Limit_LoopStops`, `_CancelNeverRetires`, `_NoTick`, `_NeverResumed`) | `EndFair` on C and A, `RetireFair`: both liveness results inherit its conditions there |
| A-R-END | readiness only: every slot taken is eventually returned: the readiness sweep's read, header and body deadlines end an idle or stalled connection, and a suspension ends by the application, its deadline or the hang-up (see [Liveness](#liveness)) | **no model**: code review (http_server.c:1022-1026, http_server_core.c:1053-1149); async_op `Progress` (`MC_Progress`) for a suspension with a deadline; h2_linger `Termination` for the drain after a 408. Limit: `MC_Limit_SlotsHeld` | `EndFair` on R |
| A-SP5 = comp_conn G-SP5 | every slot a completion loop holds is driven by it | comp_conn `DrivenOnCompletion` (control `MC_Buggy_UndrivenAccept`) | the completion slots here are all driven: one acquire path per driver (`AcceptC`, `AcceptA`), never the readiness one |
| A-M1-S4 = completion_retire S4 | no completion is dispatched to a released or reused target | `NoStaleDispatch` through `CoreRefinement`: `MC_IOU_ReuseSlot`, `MC_IOCP_ReuseSlot`, `MC_PC_ReuseSlot` (full tier); control `MC_Buggy_DispatchToReleasedSlot` | with A-SP2: the provider side of `NoStaleCompletion` |
| A-M1-S6 = completion_retire S6 | a reused record or token address never names the wrong op or token | `IdentityAcrossReuse`: `MC_IOU_ReuseToken`, `MC_IOCP_ReuseToken`, `MC_PC_ReuseToken`; control `MC_Buggy_TokenNoRefAtPost` | a completion's target is the slot's stream of the tenant that posted it, so `ops[s]` may carry the poster's identity |
| A-AO = async_op | one op's suspensions: each terminal acts on the suspension its token names; the op owns the request while pending | async_op `NoStaleResume`, `ExactlyOneTerminalAtMost`, `PendingOwnsLifecycle`: `MC_Safety_CANCEL`, `_RESET_ONLY`, `_OFF`; controls `MC_Buggy_StaleReuse`, `MC_Buggy_NoGuard`, `MC_Buggy_ForeignAdvance` | a suspension here is atomic with its terminal; this model adds the slot's reuse by other tenants and several slots |
| A-CALLER | the caller obligation: a request pointer is not kept past its request (async.h:129-135, :200, :251-252) | **nobody**: a caller obligation. `MC_Limit_RawPointerKept*` shows what it costs | `NoCrossTenantRawWrite`, and the configs with `CallerObligation = TRUE` |

### What this model guarantees

To the slot's users, within A-SP1 to A-SP5, A-M1-S4, A-M1-S6, A-AO and the bounds:

| # | User | Guarantee | Property and configs |
| --- | --- | --- | --- |
| G-P1 | every user of a slot | a slot is held by at most one connection at a time, and the free list holds exactly the free slots | `NoTwoTenants`, `FreeListSound` (`MC_*_Safety`, `MC_*_NoObligation`, `MC_R_Slots3`) |
| G-P2 | the accept path, `kl_http_server_stats` | the cap: the connections accepted never exceed `max_connections`, and on R and C an accept made against a credit always gets a slot (no accept-and-drop); A drops by design | `CreditBalance`, `AcquireFindsSlot` |
| G-P3 | the next tenant | a slot is clean when acquired: no op, no suspension, no request, no lease of its previous tenant | `FreeSlotClean` (with A-SP3) |
| G-P4 | async callers, token holders | a token resolves only its own suspension: after its suspension ended, `kl_async_complete`, `kl_async_cancel` and `kl_async_conn` refuse it whatever happened to its slot since (released, reused, suspended again by any tenant), **with or without the caller obligation on pointers** | `StaleTokenNeverResolves` (every main config, `MC_*_NoObligation` included) |
| G-P5 | the connection drivers | no event (R) or completion (C, A) of a released connection reaches the slot's later tenant | `NoStaleEventDispatch` (`MC_R_Slots3` exercises the reacquire in one batch), `NoStaleCompletion` |
| G-P6 | the accept listener, operators reading `listen_paused` | a pause means the pool has no credit (or, on completion, a post failed for the moment); a pause ends when a slot frees, or at the next sweep that can post | `PauseJustified`; `PausedResumes`, `ReleasedAcquirable` (conditional, as in [Liveness](#liveness)) |
| G-P7 | the request API | a `_server_ctx`-guarded call on a released slot or between two requests is refused; a request writer called outside a frame driving its connection is refused | `CtxRefusesReleased`, `CtxRefusesIdle`, `OutsideFrameRefused` (also without the caller obligation) |
| G-P8 | the request API, kept pointers | **not a derived guarantee: the caller obligation restated.** If the caller drops a request, response or connection pointer when its request ends, nothing reaches another request through it; the model shows only that nothing else in the pool breaks this, and what breaking the obligation costs | `NoCrossTenantRawWrite` (obligation assumed); `MC_Limit_RawPointerKept*` (not assumed) |

To comp_conn: its open item "What slot_pool must still show itself: the pool's free list and credits,
the lease's single release, and that `kl_internal_http_conn_acquire` hands out only a slot on the free list" is
G-P1 and G-P2 (the lease is released once: `lease[s]` is cleared with the credit, `CreditBalance`).

## Bounds and abstraction

- Two slots (three in `MC_R_Slots3`, `MC_Witness_StaleEventSkipped`, `MC_Buggy_NoEventGen`), three
  clients in turn (four in `MC_R_Slots3`), two requests per connection, two suspensions over the run,
  two holders (one in `MC_R_Slots3` and `MC_Buggy_TokenNoGen`). The liveness configs use one
  suspension and no holder; the two three-slot batch configs (`MC_Witness_StaleEventSkipped`,
  `MC_Buggy_NoEventGen`) none of either.
- **Why three slots for the batch**: with two, a slot released inside a batch cannot be taken again in
  that batch. A held pair leaves no credit, the listener is paused, and the batch captured no listen
  event. A third slot keeps the listener armed, so a handler's release of another connection (a failed
  write, `xrel` in `FrameOutcomes`) frees a slot that the batch's listen event takes at once (the free
  list is LIFO), ahead of the released connection's own captured event.
- One accept per listen event on readiness: the code accepts in a loop while the listener stays
  LISTENING (http_server.c:827-878); the model's `DispatchListen` takes one and the next comes with the
  next `Poll`. The accepts of one event are the same steps with nothing between them, so the
  abstraction only spreads them over batches.
- A frame is atomic with its outcome: the handler, the on_resume. A frame using a kept pointer
  (`FrameUse`) is a frame of the slot's request in progress (`busy`) that changes nothing else.
- A holder uses its token or pointer once (a done_fn, a timer firing once); a token may be copied to
  several holders (a done_fn and `on_deadline` both holding it).
- Time is not a value: `TimeoutRelease` may release any connection whose state the sweep times out
  (its deadline passed); suspensions are ended by `Hangup` (the hang-up, the deadline's cancel) or by a
  holder's token.
- On completion every `idle` or `busy` slot has one op posted (its receive or its send) and a suspended
  slot none, as in comp_conn. The op lifecycle inside a slot is comp_conn's.
- `TokenCompGen` stands for a token generation that is unique per slot tenancy but not per suspension
  (a slot-local counter): a suspension started by its own on_resume gets the generation of the one that
  ended. `TokenNoGen` checks only that the slot is suspended.

## Not modelled

- The drain (`kl_http_server_stop` with a drain): the listener's close, `comp_accept_arm` refusing in
  a drain, the drain's end (`server_teardown`'s). The completion listener's `KL_LISTENER_STATE_CLOSING`.
- `kl_http_server_free` and the pool's free (`server_teardown`'s), `kl_event_ctx_free`.
- The accept back-off on readiness (`server_accept_backoff_check`, http_server.c:257-263): a re-arm of
  the interest the listener already counts as posted; on completion the back-off is part of `af`.
- A listener whose arm hook completes inline (see the guard table): no shipped backend does.
- A failed re-arm on readiness: `server_accept_arm` returns -1 when `kl_event_add` of the listen fd
  fails, and `l_pump` then closes the listener for good (listener.c:171, `l_begin_close`); no accept
  happens again. `PausedResumes` and `ReleasedAcquirable` on R assume the re-arm never fails.
- HTTP/2 and WebSocket beyond holding a slot: a session's connection is `busy` (or `idle`) like any
  other; its cleanup at the release (`wsh->cleanup`, `h2h->cleanup`) is part of `FreeSlot`. A
  WebSocket connection's state is not in the slot: `KlWsServerConn` is allocated at the upgrade
  (http_server_ws.c:393) and freed at the release (`kl_internal_ws_server_cleanup`, :737-755). A
  `KlWsServerConn *` kept past its connection (a broadcast list not updated in `on_close`) is a
  use-after-free, not the slot ABA this model states; it is not modelled.
- The per-connection completion lifecycle (comp_conn's), the backends (completion_retire's), the op
  storage and its terminal callbacks (async_op's).
- `KlHttpServerStats`: `active_connections` is `active_count`, which the model keeps implicitly
  (`Cap - Len(fl)`); `listen_paused` is the listener's state on R and C. On the autonomous path it is
  `s->listen_paused`, which nothing sets (see below).

## Production finding

**A response used after its slot's release double-freed (glibc) or never returned (macOS). Hardened:
such a write is now refused.** CONFIRMED by a standalone reproduction before the hardening. The model
only reaches the situation (`MC_Witness_ResOnFreed`: a response write through a pointer kept past its
request, after the release; a caller-obligation violation); the memory effect was the reproduction's.
`kl_internal_http_conn_release` frees the slot's response (`kl_http_response_free`, http_connection.c:352-354),
which leaves `hdr_buf = NULL` and `hdr_cap = 0`, until the slot's next request sets it up again
(`conn_init_response`, http_connection.c:519-525, which allocates only when `hdr_buf` is NULL). Before
the hardening, a later `kl_http_response_header` (and through it `kl_http_response_json`,
`kl_http_response_error`) on that response reached `hdr_append`, whose growth loop doubled a capacity
of 0:

- glibc: `realloc(NULL, 0)` returned a minimal block, the loop went round again, and `realloc(p, 0)`
  freed `p` and returned NULL; `hdr_append` returned -1 with `hdr_buf` still pointing at the freed
  block. The next `kl_http_response_free` (the slot's next request goes through `conn_init_response`,
  which then reset a freed `hdr_buf`, or the pool's free) freed it again. ASan: "attempting
  double-free" in `kl_http_response_free`, freed by `realloc` in `hdr_append`.
- macOS: `realloc(p, 0)` returned a new minimal block, `hdr_cap` stayed 0, and the loop never ended
  (the loop thread hung, leaking a block per round).

The slot was poisoned for its next tenant too: the next request's `conn_init_response` saw a non-NULL
`hdr_buf`, reset the response (keeping the freed buffer and its capacity of 0), and that request's
ordinary first header write (`kl_http_response_json`) reached the same loop: a double free under ASan
on glibc (the independent review's reproduction).

It needs the documented misuse (a pointer kept past its request, async.h:129-135, :200), so it was a
hardening item, not a contract break. **The hardening (done):** a response with no header buffer
(`kl_internal_http_response_released`, src/protocols/http/http_response_internal.h) is refused by the head and body
setters before anything changes: `kl_http_response_header` (and so `_json`, `_error`, SSE and compression),
`_status`, `_body_borrow`, `_body_copy`, `_body_compress` and `_file`; `hdr_append` keeps the same check
as defence in depth (its only caller, `kl_http_response_header`, refuses first). A refused
`kl_http_response_file` leaves the descriptor with the caller, and `kl_http_response_stream_on_writable`
still records its callback, which no released response fires. The send paths already refused it (no write target, a sealed stream).
`kl_http_response_reset` allocates the header buffer again on such a response, and
`kl_http_response_free` stays idempotent. No allocator call happens and the slot is not poisoned: the
next tenant's `conn_init_response` sees `hdr_buf` NULL and initializes the response fresh. The misuse is
now a lost write, the same as any other refused writer. Tests: `test_http_response`
(`response_released.*`), including the reproduction above (a header write on a freed response, then a
free) and the default allocator surviving the misuse and a reuse.

How the model relates: `SlotPool.tla` is unchanged. Its `RawFacts` (`api` = `res`) accepts every
response use and does not represent the response's buffer; `MC_Witness_ResOnFreed` still shows the
write being attempted on a freed response (the caller obligation broken), and the consequence of that
attempt is now a refusal rather than heap corruption or a hang. No property of the model depended on
the consequence.

A second, minor observation (no behaviour change): `KlHttpServer.listen_paused` is never set to 1 at
`74654daf` (only cleared, http_server_core.c:863-866); the readiness and counted completion paths
report the listener's state instead, and the autonomous path never pauses. The branch at :863-866 is
unreachable, and `kl_http_server_stats` reports 0 on the autonomous path, which matches that path (it
drops instead of pausing).

## Tiers and timing

See [`tiers.txt`](tiers.txt): 47 configs in the subset, 3 more in the full tier (the accept window of
two, and completion with the caller obligation dropped). Every claim a full-only config makes is made
by a subset config under the same `Model`.

**This model's own cost: about 226 s for its full tier (50 configs) and about 174 s for its subset (47
configs), at 4 jobs.** Measured CI-like (`tools/check_tla.sh` on an x86-64 Linux host, pinned to 4
CPUs, `TLC_JOBS=4`, `TLC_HEAP_MB=2558`, TLC 1.7.4, JDK 21, one run at a time, in a private network
namespace; the host carried other users' load, a load average of about 17 on 128 CPUs):

| Run | Configs | Wall |
| --- | --- | --- |
| this model, subset | 47 | 173.6 s |
| this model, full | 50 | 225.7 s |
| whole tree, subset, `4fa9e8be` | 388 | 773.9 s |
| whole tree, subset, with this model | 431 | 809.6 s (+35.7 s) |
| whole tree, full, `4fa9e8be` | 473 | 1061.1 s |
| whole tree, full, with this model | 519 | 1293.8 s (+232.7 s) |
| this model, subset, `74654daf` | 47 | 169.6 s |
| this model, full, `74654daf` | 50 | 223.7 s |
| whole tree, full, `74654daf`, with this model | 523 | 1333.7 s |

The last three rows were measured on `74654daf` with this model as it is here (its 50 configs; the
base gained four configs elsewhere), one after the other on the same 4 CPUs, each started at a load
average below 10; the whole-tree full tier took about 22 minutes, its slowest config
`http1_reuse/MC_Main_NoNestedDrive` 487.6 s. The other whole-tree rows were measured before the review fixes, with this model at 43 and 46 configs; the
fixes add four configs of about 1 s each and one of about 23 s (`MC_Limit_SlotsHeld_C`).
The whole-tree runs ran one after the other on the same 4 CPUs; the full-tier runs were each started
once the host's load average had fallen below 20, and the load average was 0.4 to 2.7 at each of the
four starts. The full-tier delta is within the
same order as the run-to-run variance: the slowest shared config, `http1_reuse/MC_Main_NoNestedDrive`,
took 463.5 s in the base run and 527.0 s in the run with this model. A first base full-tier run that
overlapped another user's load (a load average up to about 130) timed that config out at its 2400 s
bound and is not counted. Both whole-tree tiers stay inside `tla.yml`'s TLC step limits (55 minutes
for the subset, in a 60-minute job; 70 for the full tier, in an 80-minute job).

The makespan is the liveness configs: `MC_Live_C2` (about 167 s, full tier), `MC_Live_R` (about
136 s) and `MC_Live_C` (about 85 s); TLC checks their temporal properties on the whole state space
(`-lncheck final`). The largest safety state space is `MC_C_NoObligation` (1.3 million distinct
states, about 49 s). Two configs carry a `\* timeout:` allowance in case the CI runner is slower than
this host (about half its speed for the http1_reuse configs measured there): `MC_Live_C2` 1200 s and
`MC_Live_R` 900 s, against the 600 s default.

## Regression tests

- `StaleTokenNeverResolves`, `MC_Buggy_TokenNoGen`, `MC_Buggy_TokenCompGen`: `async_identity.*`
  (tests/protocols/http/test_http_async.c), through async_op's configs.
- The other controls have no dedicated test.
