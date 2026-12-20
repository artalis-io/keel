# http1_reuse: request identity on a kept-alive HTTP/1.1 connection

`Http1Reuse.tla` models one connection slot from a request's head to its terminal, and the one
transition that makes the connection eligible for the next request (`conn_keepalive_reset`). It was
derived from the source at `8d5075f3`, and line numbers below are that tree's unless a row says
otherwise. It has since been re-corresponded to the tree recorded in `model-sync.txt` (the request
body rules and the request writers' frame rule of 28591cc7, and the suspension frame rule after it):
see "Main after the frame rules" below, and the notes in `model-sync.txt` for what changed in each
modeled file.

## Why a separate model

`async_op` has the suspension's identity but one abstract "active" state: no input, no framing, no
response. `h2_linger` starts after the last output. `server_teardown` starts at the stop and treats a
connection's end as one step. None has a request identity, a position in the input, or the transition
into the next request, and adding them to any would multiply that model's states by dimensions its
own properties never read. The four share code, not variables; the assumptions between them are in
"Assumed from other models".

## Identities and authority

| Identity | Model | In the code |
| --- | --- | --- |
| request | `gen` | none. The request and response live in the slot (`KlHttpConn.req`, `.res`) and every request of every connection of the slot uses the same storage |
| connection | `cid` | `comp_gen`, which moves at the release only |
| slot | the one connection record | `pool_slot` |
| suspension | `op`, `own` | `async_gen`, per server, never reused |

| Authority | Path | May change | Checked by the code |
| --- | --- | --- | --- |
| request pointer | `req._server_ctx` in slot storage | the state (`ExtSend`, `ExtAwait`), reading (`ExtResume`) | `_server_ctx` set, the state, and a frame that drives the connection (`request_handling_conn`, `kl_http_conn_in_driving_frame`); reading (`ExtResume`) needs no frame |
| response pointer | slot storage | the response's output (`ExtStream`) | the stream's own state (`http_response.c:841`, `1130`) |
| connection pointer | the slot | the state, the pending op (`ExtSuspend`) | the state, no op pending, and a frame that drives the connection unless `kl_http_server_free` runs (`kl_async_suspend`: `kl_http_conn_in_driving_frame`, `s->freeing`) |
| token | server, slot, `async_gen` | the request's continuation (`Resume`) | that suspension is the pending one (`async.c:319-326`) |
| posted receive | the slot's stream | whatever the CURRENT state dispatches it to (`RecvDone`) | `comp_closing` (`completion_http_server.c:1249`) |
| posted send | the slot's stream | the response's end (`SendDoneC`) | `comp_closing` (`:1507`), the end mark (`:1486`) |
| reader callback, resume, handler | the frame driving the request | anything above, in the frame | `dispatch_depth` only decides who drives (`async.c:524`) |

Logical termination (`ans`), reuse eligibility (`Reuse`) and physical retirement (`rq`, `sg`, `op`,
`work`) are separate. Something outstanding at a reuse is not by itself a violation: the properties
judge what it can then do (`MC_Witness_OutWorkSafe`: isolated). On main a reuse with a receive posted
or a suspension pending is no longer reachable (`MC_Main_NoReuseWithRecv`, `MC_Main_NoReuseWithOp`;
they were the witnesses `OutRecvSafe` and `OutOp` at `8d5075f3`).

## Properties

| Property | Group | Meaning |
| --- | --- | --- |
| `AcquireInFrame` | acquisition | a suspension or a state write is accepted only inside the frame handling that request |
| `TokenOwn` | expiration | a token acts on no request but its own |
| `CallbackOwn`, `SlotOwn` | expiration | a request, response or connection handle acts on no later request of the connection / of the slot's next connection |
| `SendOwn` | expiration | a send's completion ends no other request |
| `RecvOwn` | expiration | no two receives are posted at once (they share one buffer) |
| `PendingOwns` | expiration | while an op is pending its connection stays suspended |
| `BodyStaysBody`, `NextStaysNext`, `NoInputLost` | input | a head is parsed only from a head unit; a body core takes only its own body; reuse skips nothing of the next message |
| `ReuseFramed`, `From_*` | reuse | reuse only with the framing finished (split by the path it came from) |
| `NoEarlyHead`, `OneDispatch`, `OneTerminal` | exactly once | no head under an unfinished request; one dispatch and at most one terminal per request |
| `NoStartInFree`, `NoStartAfterRun` | teardown | no request starts inside `kl_http_server_free`, or after `kl_http_server_run` returned |
| `EligibleKept`, `NextRead` | temporal | an eligible connection reaches its next request and reads it |
| `NothingFedPastEnd`, `KeepOnce`, `NotifyOnce`, `BodyWhole` | input | the parser gets nothing after its message's end; an ended keep-alive never returns; `on_complete` once; no gap in a body |
| `PlainNotParked` | input | a plain route (its body read before its handler) never waits in the body phase for a body it has had: `kl_http_request_await_body` is refused there (`PlainAwait = FALSE`) |
| `FrameOwn`, `DriveOnce`, `ReleaseOnce` | frames | a frame that was re-entered goes on only with its own request, hands a response over once, and does not end the connection again |
| `WriteInFrame` | acquisition | as `AcquireInFrame`, for the request writers |
| `EligibleWant` | temporal | as `EligibleKept`, judged by what the client asked rather than by the per-path calls |
| `BodyEnds`, `SendEnds` | temporal | the sweep's bounds on READING_BODY and SENDING |
| `NoReuseAfterEnd` | end keep-alive | a request whose `kl_http_request_end_keepalive` returned 0 is its connection's last: no reuse after it, and no upgrade (WebSocket, h2c) at its dispatch |

Acquisition and expiration are separate tags and separate invariants: acquiring outside the frame is
never counted as a survival into another request, nor the reverse.

## The baseline

`MC_Main_RP`, `_RT`, `_CP`, `_CT` hold on main for every caller the API accepts (callers outside a
frame, past the body's end, a pause and resume inside `on_data`, a resume that awaits in its own
frame), handles excepted: every safety property but the handle properties `CallbackOwn` for a kept
handle and `SlotOwn` (documented limits, `MC_Limit_*`). Since the dispatch carry
(`docs/architecture/dispatch_carry.md`) that includes `NoStartInFree` and `NoStartAfterRun`
(`MC_Main_NoStart*`) and `OneHeadPerFrame`. `MC_Main_Live_*` keep the progress properties, `MC_Main_No*` state that the
nested drive and a reuse with something outstanding are no longer reachable, and `MC_Witness_*` keep
the states reachable, `MC_Witness_Again*` one per legitimate way to reach a next request.

Main's design constants (`Http1Reuse.tla`, CONSTANTS): `Guard = {"parsed"}` (the reuse needs the body
to have ended, `kl_http_conn_body_done` in `conn_send_complete`), `Flags = TRUE` (the per-path
`conn_end_keepalive` calls stay), `PastInput = "e2d"` (input after the body's end is refused at the
body core's entry and read nowhere: `conn_ingest_body`, `kl_http_conn_body_read_stopped`),
`OffState = "stray"` (a plaintext completion receive outside READING / READING_BODY is never parsed:
`kl_internal_http_conn_stray_input` keeps it for a suspended body that is not over, else accounts it as an
overrun; keep-alive ends either way), `D = TRUE` (`kl_internal_http_comp_post_read` posts nothing inside a
frame), `PostOnce = TRUE` (the reuse and the resume post no second receive), `Backstop = TRUE` (the
sweep releases a timed-out completion connection with nothing posted), `WriteFrame = TRUE` and
`LateAwait = TRUE` (both request writers need a frame, `request_handling_conn`), `PlainAwait = FALSE`
(`kl_http_request_await_body` is refused on a plain route), `SuspendFrame = TRUE` (`kl_async_suspend` needs
a frame that drives the connection, or the free), and `CarryPass = TRUE` (the dispatch carry: a
kept-alive TLS connection that may hold its next request, a resume into the body with input held and
an out-of-frame body resume with input held are marked and driven by the server loop's carry pass,
action `Carry`, never in the frame that answered or resumed; `kl_internal_http_server_carry`).

### Main after the frame rules

At `8d5075f3` main held only for a caller that used its own request inside its frames, and 28
`MC_Defect_*` configs failed. Run with main's constants above (each config's own caller behaviour and
bounds kept), 25 of them hold. Each is kept as a passing config under main's constants, renamed
`MC_Main_<name>` (`MC_Main_From_early`, `MC_Main_BodyStaysBody_CT`, ...), with its own bounds and
caller flags: they are the only configs that check main with a second request body and two
suspensions (`MaxBody2 = 1`, `MaxSus = 2`). `MC_Main_RP`, `_RT`, `_CP`, `_CT` check the same
properties for every caller at the smaller bounds. The "Closed by" column is read from the code and the
constants; the ablations that are checked one at a time are listed after the table.

| Former defect config(s) | Property | Closed by |
| --- | --- | --- |
| `AcquireInFrame`, `From_ext_suspend` | `AcquireInFrame`, `From_ext_suspend` | `kl_async_suspend` refused outside a frame that drives the connection (`SuspendFrame`) |
| `From_ext_send`, `Answer_C` | `From_ext_send`, `SendEnds` | the request writers refused outside a frame (`WriteFrame`); for `SendEnds` also the sweep's release of a connection with nothing posted (`Backstop`) |
| `ReuseFramed_C`, `_R`, `From_early`, `From_leftover_suspend`, `From_fed_suspend`, `From_resumed_suspend` | `ReuseFramed`, `From_*` | the reuse needs the body to have ended (`Guard = {"parsed"}`) |
| `BodyStaysBody_R`, `_RT`, `_CP`, `_CT` | `BodyStaysBody` | the guard above, and a head is parsed only in READING |
| `NextStaysNext_C`, `_R`, `OneDispatch_R` | `NextStaysNext`, `OneDispatch` | input after the body's end refused (`PastInput = "e2d"`) |
| `NoEarlyHead`, `NoInputLost`, `PendingOwns`, `OneDispatch_C`, `OneTerminal`, `TokenOwn` | as named | off-phase input never parsed (`OffState = "stray"`), the writers' frame rule |
| `RecvOwn_ext`, `RecvOwn_feed` | `RecvOwn` | no receive posted inside a frame (`D`), one posted receive (`PostOnce`) |

### The dispatch carry on main

`NoStartInFree` and `NoStartAfterRun` (another op's terminal, or a late worker, completes a suspension
inside `kl_http_server_free` or after the run returned, and its resume starts a request) hold on
main: a resume starts nothing in its frame, and the carry pass runs only inside the loop. The ok
configs `MC_Main_NoStartInFree_R`, `_C` and `MC_Main_NoStartAfterRun_R` check them, and with
`CarryPass = FALSE` the mutations `MC_Buggy_NoCarry_NoStartInFree_R`, `_C` and
`MC_Buggy_NoCarry_NoStartAfterRun_R` fail them. An owed on_complete (`ow`) is delivered by the carry
pass once marked (`OwedNotLost` accepts a marked one).
`OneHeadPerFrame` (a drive dispatches at most one request head; `fh`, reset by every action that opens
a frame) holds in `MC_Main_RP`, `_RT`, `_CP`, `_CT` and fails with `CarryPass = FALSE`
(`MC_Buggy_NoCarry_OneHeadPerFrame`, readiness: the frame that answered reads the next held request
on). The completion side of that mutation is not a separate config: this model's completion answer
completes in its own frame (`SendDoneC`), so the chain through an answer that completes inline is not
in it; the native suite checks it on every loop (a kept-alive answer resumed by the carry pass leaves
its next held request to a later iteration). The controls whose violation needs a
resume, a body resume or a redrive that drives the connection in its frame (`MC_Buggy_NoD_*`,
`MC_Buggy_Main_NoD_DriveOnce`, `MC_Buggy_FreeOnly_AfterRun`, `MC_Buggy_NoLive_InFree`) and the
witnesses of the nested drive and of the held next request driven in-frame (`MC_Witness_NoD_*`,
`MC_Witness_HeldNext`) run with `CarryPass = FALSE`: with the carry pass those paths do not exist.
`MC_Witness_CarriedNext` and `MC_Witness_CarryHead` show the carry path instead: the next request
held after a reuse is marked, and the carry pass dispatches it.

The limits are unchanged:
`MC_Limit_CallbackOwn_req`, `MC_Limit_SlotOwn` (a kept handle, `http_request.h`),
`MC_Limit_EligibleWant` (a conservative end after an early suspension's resume; also reached by the witness `MC_Witness_SuspendedNotReused`), `MC_Limit_EligibleWant_Owed` (with no suspension: a conservative end after an answer selected by the on_data that carried a Content-Length body's last unit) and `MC_Limit_ParserGap`
(an assumption test of the design).

Non-vacuity of main's constants, each removed alone (`MC_Buggy_Main_*`, `MaxBody = 1`): `SuspendFrame` ->
`AcquireInFrame`, `WriteFrame` -> `WriteInFrame`, `Guard` -> `ReuseFramed`, `PastInput = "parse"` ->
`NothingFedPastEnd`, `PlainAwait` -> `PlainNotParked`, `D` (completion, TLS) -> `DriveOnce`. The
split of `ReuseFramed` by path keeps a control each, with the former defects' bounds and callers:
`MC_Buggy_Main_NoGuard_From_early`, `_From_leftover_suspend`, `_From_fed_suspend`,
`_From_resumed_suspend` (the guard removed), `MC_Buggy_Main_NoGuardWriteFrame_From_ext_send` and
`MC_Buggy_Main_NoGuardSuspendFrame_From_ext_suspend` (the guard and the frame rule of that path).
`SendEnds` on completion fails only with both the writers' frame rule and the sweep's backstop
removed (`MC_Buggy_Main_NoWriteFrameBackstop_SendEnds`); either one alone keeps it. What
`MC_Main_No*` rule out is reachable without main's elements: a nested drive with `D` off
(`MC_Witness_NoD_Nested`, `MC_Witness_NoD_NestedReuse`), and a reuse with an op or a receive
outstanding under the constants of `8d5075f3` (`MC_Witness_Main8d50_OutOp`,
`MC_Witness_Main8d50_OutRecvSafe`); no single element removed reaches those two at these bounds. Removing
`OffState = "stray"` (to "parse" or "park") or `PostOnce` alone breaks nothing at these bounds: with
the other elements in place no completion receive lands outside READING / READING_BODY with
something to parse, and none is posted twice. The properties they protect keep the design mutations
as their controls (`MC_Buggy_OffParse_*`, `MC_Buggy_OffPark_*`, `MC_Buggy_NoPost_RecvOwn`).

### End keep-alive (`kl_http_request_end_keepalive`)

`EndApi` selects the call's design. `"off"` (every config before it) adds no step and no state.
`"main"`, the tree: `EndCall` is taken only in a frame that drives the request (the dispatch frame,
`HeadIn`: pre-body middleware or the handler; an op's `on_resume`, `Resume`). It ends `keep` and
records the request in `eg`, the requests whose call returned 0. A head may ask for an upgrade; it is
taken (`Upgraded`: the connection leaves HTTP/1.1 and lives on) unless the request's call was accepted
(`UpgradeTaken`). An out-of-frame call is refused, so `"main"` has no `ExtEnd` step (-1, nothing
changed). `NoReuseAfterEnd` tags a reuse (`Reuse`) or an upgrade after a request in `eg`.

| Config | Expect | What it shows |
| --- | --- | --- |
| `MC_Main_EndReuse_RP`, `MC_Main_EndReuse_CP` | ok | main with the call from both frames and upgrades possible: `NoReuseAfterEnd`, `KeepOnce` (monotone), and the identity properties |
| `MC_Buggy_EndNoFrame_NoReuseAfterEnd` | violates `NoReuseAfterEnd` (trace `ExtEnd`) | the call accepted outside a frame (`"noframe"`): a kept pointer of the first request gets 0 after the connection was reused |
| `MC_Buggy_EndNoGate_NoReuseAfterEnd` | violates `NoReuseAfterEnd` (trace `ReadEvent`) | upgrades not declined (`"nogate"`): a pre-body call is overridden by the upgrade |
| `MC_Witness_Ended` | violates `W_Ended` | the call is accepted: `NoReuseAfterEnd` is not vacuous |

Abstracted: the call from the other frames that drive a request. A body reader's `on_data` and
`on_error` (`BodyIn`, `BodyError`) and a frame that calls it after suspending its request (the
handler after `kl_async_suspend`, a `SUSP` state) take no `EndCall` step of their own. Under main
the call only ends `keep` and adds the request to `eg`, and `keep` never comes back (`KeepOnce`).
`keep` decides reuse only when the request's answer finishes (`Finish`), and an upgrade is decided
only at the dispatch, where `HeadIn` already explores the call. Every one of those frames runs
before its request's `Finish`, so a call there leads to the same reuse decision as the call made in
the dispatch frame: `NoReuseAfterEnd` covers them by monotonicity. The C tests exercise them (a cut and a refused body's `on_error`, a call
after the suspension, a completion nested in the request's own frame).

Not modelled: the head's bytes (the `Connection` line, and that a committed head is left as it is):
the C tests (`test_http_end_keepalive`, `end_keepalive.a_committed_head_keeps_its_fields` and the
stream case) and the head-guard mutation cover them.

### The defects at 8d5075f3 (history)

Where the code at `8d5075f3` permitted each former defect (line numbers of that tree):

| Config | Caller behaviour | Where the code permits it |
| --- | --- | --- |
| `From_early`, `ReuseFramed_*`, `BodyStaysBody_*` | own request, in frame | `http_connection.c:1048-1052` returns the handler's state without `conn_end_keepalive` |
| `From_leftover_suspend` | own, in frame | `http_connection.c:1057-1062` (and 1049-1051 for a handler that suspends) |
| `From_fed_suspend` | own, in frame | `http_connection.c:2109-2110`, `2142-2143` |
| `From_resumed_suspend` | own, in frame | `async.c:498-499`: a resume that suspends again, then answers |
| `From_ext_send` | own, outside a frame | `http_server_core.c:1218-1222` (READING_BODY accepted) |
| `From_ext_suspend`, `AcquireInFrame` | own, outside a frame | `async.c:389-391` (the state, not the frame, is checked) |
| `PendingOwns`, `OneDispatch_C`, `TokenOwn`, `OneTerminal` | own, outside a frame | `completion_http_server.c:1369-1383`: a receive that lands in SUSPENDED or SENDING reaches `comp_drive_reading` |
| `RecvOwn_*` | outside a frame, or a pause and resume inside `on_data` while the dispatch feeds | `completion_http_server.c:207` posts whether or not one is posted; `:1634-1653`, with `comp_in_body_drive` not set by the dispatch |
| `NoEarlyHead`, `NoInputLost` | a pause and resume inside `on_data` while the dispatch feeds | as above, then `:1369-1383` |
| `NextStaysNext_*`, `OneDispatch_R` | awaits the body past its end | `http_connection.c:2122-2148` gives the parser what follows; `2098-2104` completes again |
| `NoStartInFree_*`, `NoStartAfterRun_R` | a terminal callback, or a late worker, completes another op | `async.c:559-560`, `completion_http_server.c:729-731` then `:206`, `http_connection.c:2156-2168`; closed by the dispatch carry (a resume drives nothing) |
| `CallbackOwn_req`, `SlotOwn` (Limit) | keeps a handle | `http_server_core.c:1174-1194`, `http_response.c:841`, `1130` |

| `NestedDrive` (`DriveOnce`, `FrameOwn`, `ReleaseOnce`) | a resume awaits and un-pauses the body in its own frame, completion over TLS | `completion_http_server.c:1628-1651` drives from inside `async.c:492-494`, which then drives again (`:537`) |
| `ExtAwait` (`OneTerminal`, `PendingOwns`) | awaits the body while the answer is being sent, then suspends | `http_server_core.c:1178-1181`; the send's completion ends the request whatever the state (`completion_http_server.c:1519`) |
| `Answer_C` (`SendEnds`) | answers outside a frame with nothing posted, completion | nothing drives it, and the sweep's cancel (`http_server_core.c:981`) has nothing to complete |
| a bodyless request that awaits a body | in frame | `request_body_complete` is never set for it: the parser is fed once more (`http_connection.c:2121`); on a plain route that is a second dispatch (`:2137-2139`) |

## Four facts, and how existing state expresses them

| Fact | Model | Existing state |
| --- | --- | --- |
| the message's framing ended | `rem = 0` | transport receipt `request_body_received` against `content_length` |
| the parser's verdict is final | `rbc` (`pd` under `ParserGap`) | `request_body_complete`; none is needed for a bodyless request (`content_length == 0 && !chunked`) |
| the execution frame ended | `nest = 0` | `dispatch_depth` |
| the transport operations retired | `rq`, `sg` | `comp_recv_posted`, `comp_ops` |

No added state is needed for their relation. The one fact no existing field expresses is which request
a kept handle was issued for (`MC_Buggy_NoHandle_*`): the storage is the slot's.

## Candidates

`MC_Fixed_*` hold for a parametric design with no acquisition rule: `Guard` (framing, over-read, op,
running), input after the end refused at the body core's entry (`ingestf`), off-phase input ending the
connection, no body receive from inside a frame, one posted receive, no await while the answer is
sent. It is an input to a decision, not a proposal. `MC_Fixed_Acquire_*` check acquisition with every
expiration mechanism absent; `MC_Fixed_Expire_*` the reverse. `MC_Fixed_Witness_*` keep every kind of
legitimate reuse reachable, `MC_Fixed_Live_*` require it, and `MC_Buggy_NeverReuse` (safe, never
reuses) fails. Exactly four conditions are necessary and, with the per-path calls kept, sufficient for
a caller that acts only inside its frames: the framing term, the running term, the refusal past the
end, and no body receive from inside a frame. The same four are sufficient for every other caller with
both acquisition rules in place. Without the per-path calls the over-read term is necessary too.

Each `MC_Buggy_*` removes one element and fails for the named property. Other invariants it also
breaks (`AcquireInFrame` and `WriteInFrame` fail in all of these but the last three rows, since no
acquisition rule is in force):

| Removed | Also violated |
| --- | --- |
| framing | `ReuseFramed`, `BodyStaysBody`, `NoInputLost` |
| over-read | `NoInputLost` |
| running | `NoStartInFree`, `NoStartAfterRun` (covering the free only: `NoStartAfterRun`) |
| refusal past the end | `NothingFedPastEnd`, `NextStaysNext`, `KeepOnce`, `NotifyOnce`, `OneDispatch` |
| refusal keyed on `request_body_complete` | `NothingFedPastEnd`, `OneDispatch` |
| off-phase input parsed | `NoEarlyHead`, `PendingOwns`, `OneDispatch`, `NextStaysNext`, `NothingFedPastEnd`, `KeepOnce`, `OneTerminal` |
| off-phase input parked | `BodyWhole`, `NextStaysNext`, `NoInputLost` |
| one posted receive | `RecvOwn` |
| no receive from inside a frame | `DriveOnce`, `FrameOwn`, `ReleaseOnce` |
| no await while sending | `OneTerminal`, `PendingOwns`, `NextStaysNext`, `BodyWhole` (and, without the op term, `TokenOwn`) |
| reuse waits for the send | `SendOwn` |
| token identity | `TokenOwn` |
| handle identity | `CallbackOwn`, `SlotOwn` |
| the writers' frame rule (SuspendFrame kept) | `WriteInFrame` |

## Correspondence

| Action | Code |
| --- | --- |
| `HeadIn` | `http_connection.c:797-1156` |
| `BodyIn`, `Take`, `Fed`, `Plain` | `http_connection.c:2068-2150`, `1589`; `http1_chunked.c:36-230` |
| `Stops`, `StopFeed` (a feed a reader callback ended; the paused arm of `BodyIn`) | `http_connection.c:526-547` (`conn_body_feed_stop`, `conn_keep_body`), `1041-1064`, `1137-1166`, `2226-2241`; `http1_chunked.c:142-150` |
| `Invoke`, `Answer`, `Wait` | `http_connection.c:546-576`, `581-591`, `609-634`; `completion_http_server.c:163-175` |
| `Drive` | `http_connection.c:1538-1568`; `completion_http_server.c:736-757`, `697-733` |
| `Finish` | `http_connection.c:1413-1448` |
| `Reuse` | `http_connection.c:1369-1400`; `completion_http_server.c:203-208` |
| `EndConn` | `http_connection.c:1769-1881`; `completion_http_server.c:180-190` |
| `ReadEvent`, `SendProgress` | `http_connection.c:1209-1365`, `1538-1568`; `http_server.c:789-812` |
| `Redrive` | `http_connection.c:2156-2168`; `async.c:546-560`; `completion_http_server.c:912-1014` |
| `RecvDone`, `OffPhase` | `completion_http_server.c:1245-1384`, `894-900`, `823-835` |
| `SendDoneC` | `completion_http_server.c:1504-1520`, `1390-1502` |
| `Suspend`, `Resume`, `CancelOp` | `async.c:375-420`, `465-605`, `612-660` |
| `Owed`, `OwedStop`, `Deliver` | `http_connection.c` (`conn_body_complete`, `kl_internal_http_request_body_complete`, `conn_deliver_owed`, `kl_internal_http_conn_resume_body`); `http1_parser_llhttp.c` (`on_message_complete`) |
| `ExtSend`, `ExtAwait`, `ExtResume` | `http_server_core.c:1201-1222`, `1099-1118`; kept bytes first: `http_server_core.c:1126-1146`, `async.c:565`, `completion_http_server.c:1590-1595`, `1666-1688` |
| `BodyTimeout`, `BodyError`, `Die` | `http_server_core.c:900-985`; `http_connection.c:2000-2038`, `1346-1354` |
| `Release` | `http_server_core.c:680-717`; `http_connection.c:165-206`, `300-357` |
| `StopRun`, `FreeBegin`, `FreeEnd` | `http_server.c:525`; `http_server_core.c:477-488`; `async.c:644-655` |

Prohibited transitions, and what prohibits each:

| The model has no step that | Because |
| --- | --- |
| reuses with a stream not ended | `conn_send_complete` (`http_connection.c:1417`, `1424`, `1430`) |
| reuses after over-read input | `conn_note_overrun` (`:519-521`) |
| reuses after a handler that ran before its body answered or suspended at dispatch | `:951-961` |
| reuses after a mid-body answer, or a body error | `:1063-1066`, `2111-2114`, `2144-2147`, `2085-2089`, `2127-2131`, `1771` |
| suspends in SENDING, READING, DRAINING, CLOSED, or (plain route) while reading the body | `async.c:389-391` |
| suspends outside a frame that drives the connection, unless the free runs (`ExtSuspend` under `SuspendFrame`) | `kl_async_suspend`: `kl_http_conn_in_driving_frame`, `s->freeing` (this tree) |
| writes a request's state outside a frame that drives it (`ExtSend`, `ExtAwait` under `WriteFrame`) | `request_handling_conn` (28591cc7) |
| parses a head from input outside READING (`OffState = "stray"`) | `kl_internal_http_conn_parse_headers`, `kl_internal_http_conn_stray_input` (28591cc7) |
| suspends while an op is pending | `async.c:392` |
| accepts a token that is not the pending suspension's | `async.c:319-326`, `471-474` |
| accepts a state writer in READING, SUSPENDED, DRAINING, CLOSED | `http_server_core.c:1174-1194` |
| posts a receive in the body phase while one is posted | `completion_http_server.c:168`, `1638` |
| reads the next head in the same frame over an unfinished answer | `completion_http_server.c:996` (TLS: only in READING) |
| delivers an I/O completion in the free | `kl_internal_http_comp_quiesce_accepts` drops all but accepts (`:1716-1728`) |
| reuses the slot with something posted | `http_server_core.c:692-696` |
| writes to the wire between requests through a response pointer kept past its request (a direct `kl_http_response_send` on the reset response) | `conn_keepalive_reset` unbinds the response until `conn_init_response` binds it again, and `kl_internal_http_response_send_driven` refuses it (`res_has_wire`); on a completion loop `kl_http_response_send` already refused it (`kl_internal_http_comp_owns_output`). `kl_http_response_end_stream` refuses a reset response anyway (its body is not a stream) |
| sends two response ends | one direct send, posted only on an idle queue (`:750-751`, then `:391-396`), or the end mark (`:1486`) |

## Completeness: every writer of the modelled state

State written in `src/protocols/` (found by a search for each field; `http_connection.c` unless
named). Modelled, in order: 174 (`Release`), 473 and 1436, 497, 512-521, 535-538, 547-576, 587,
611-634, 816, 832-841, 946-961, 994-1066, 1084-1086, 1127-1154, 1311-1332, 1348-1352, 1371-1398 (the
only write of READING after a request), 1561-1563, 1763-1889, 2017-2032, 2050-2149, 2218; `async.c`
402-420, 433-438, 485-518, 633; `http_server_core.c` 693, 1102, 1113, 1204, 1221;
`completion_http_server.c` 99-133, 163-208, 237-242, 626-654, 728-771, 957-1013, 1247-1369, 1489,
1506-1519, 1560-1573, 1643-1653.

Excluded, with the reason:

| Writer | Reason |
| --- | --- |
| `http_connection.c` 638-677; `http_server.c` 283, 291, 726-728; `completion_http_server.c` 1064-1068, 1207-1230 | before the first request (handshake, PROXY header); they write READING or CLOSED only from those states |
| 660, 852, 869, 1283; `completion_http_server.c` 759-780, 814-835; `websocket/`, `http2/` | an upgrade leaves HTTP/1.1 for good. A receive that lands in SENDING or SUSPENDED (`OffPhase`) can also reach the preface test at 819: the same defect, one more outcome |
| 897-909 | 100 Continue failed: closes; its success is interim output ahead of the response, ordered by the queue (`completion_http_server.c:750`) |
| `conn_dispatch_request_body`'s head-time 413 for a declared Content-Length over `max_body_size` (`kl_internal_http_conn_reject_final`, 1071-1075 in this tree) | an unmodeled transition: the spec has no head-time reject step (`BodyError` needs `st = "BODY"`, `rem > 0`, `Avail > 0`, and this refusal is taken at the head, before the body phase). Assumption: it ends keep-alive before any reader, handler or frame callback exists, so the connection can only drain and close, never reach `Reuse` (as the reader factory's 415 and the head-time 500s) |
| 1165-1166, 1241-1242; `completion_http_server.c` 888-889 | head buffer growth restarts the same head's parse. Reached off phase they also clear the request: the same defect as `OffPhase` |
| 1455-1520 | the asynchronous file backend: no creator (`kl_file_io_create` returns NULL) |
| 1551, 1627-1644, 1897-1976 | the drain's own accounting: keep-alive is off by then, no path back (`:1771`) |
| `completion_http_server.c` 324-360, 552 | the output queue's bookkeeping and its close: `Closed` |
| `http1_parser_llhttp.c` 145 | `keep` at the head. Run again only by `NextStaysNext`'s step |
| `conn_end_keepalive` in `conn_init_response` (497) | the graceful drain only ends keep-alive |
| a handler that assigns the public field `req->keep_alive` | not modelled: assumed not done |

## Assumed from other models, and why

| Assumption | Model or evidence |
| --- | --- |
| `async_gen` is unique per server and a token is checked without reading the op | `async_op` (`NoStaleResume`); review |
| a closing connection posts nothing and is released by its last completion | `h2_linger`, `server_teardown` (`NoReleaseWithOp`); review |
| an event of a released slot's old connection is dropped (`comp_gen`) | `h2_linger` (`MC_Buggy_NoGenGuard`); review |
| each event is one atomic loop-thread step; a worker only enqueues | review (`async.h`, execution context) |
| a thread that acts for the server's loop holds its execution context through a hand-off the embedder synchronizes (the loop thread stays blocked until it returns), annotated with `kl_http_server_exec_transfer_in` / `_out` calls the embedder balances: one `_out` per `_in`, on the same thread, with its value, in reverse order. The calls carry the loop's innermost frame to the receiving thread and give its own back; the authority is the calling thread's innermost frame | not modelled, and not checked here: the model has one execution context and no hand-off thread (a formal-coverage gap, [`../README.md`](../README.md#formal-coverage-gaps)). Native tests: `test_http_async` (`async_exec.a_hand_off_from_the_handler_may_suspend_its_connection`, `async_exec.a_hand_off_without_transfer_in_cannot_suspend`, `async_exec.the_transfer_carries_the_frame_outside_a_run`, `async_exec.balanced_transfers_restore_the_frame_every_time`, `async_exec.every_ordering_of_two_nested_transfers_ends_in_the_right_frame_or_none`, `async_exec.a_frame_of_another_servers_connection_on_top_cannot_suspend_through_a_kept_pointer`, `async.a_handler_regains_its_authority_after_a_nested_frame_returns`). Mutation-checked when the mechanism changed: no restore on a frame's exit, no transfer carry, no restore on `_out`, no check before it, a NULL install for a server in no frame, per-pool authority. Caller obligation, partly checked: an `_out` that finds the thread out of the frame its `_in` installed (an install of no frame included) leaves no frame; an `_out` never made, made on another thread or with another thread's value, and an unsynchronized hand-off, are not detected; review |
| the request parser stops at the end of the message it was given | review of `llhttp_parse`; not model evidence |
| a request body's reader gets at most one `on_error`, never after `on_complete`, and none once the body was marked as ended in an error (`body_cut`: set before the call, refusing `kl_http_request_await_body` for the rest of the request) | not modelled: a gap. No TLA+ property states exactly-once `on_error`; `BodyError` and `Die` carry no reader callback. Evidence: `test_http_body_truncated`, `test_tls_integration` (cut TLS bodies), `test_http_request_frame` (`on_error` row); review |

## Tiers

[`tiers.txt`](tiers.txt) splits the configs into the subset (`make check-tla-subset`, the fast tier
CI runs on every pull request that does not run the full tier) and the full qualification (`make check-tla`, every config: run by CI
when a change's scope requires it, nightly, on `release/**` pushes and on dispatch, and required
before a release; [when CI runs which](../README.md#tiers)).
The subset is a bounded subset of the full tier, never a substitute for it where it is required. `tiers.txt` lists each
config with its measured runtime, what it shows and its bounds, the generated coverage matrix (each
property: the subset and full-only configs that hold it or expect it violated), and each claim kept
in the full tier only, with its reason. `tools/check_tla.sh` validates it before TLC runs
([the rules](../README.md#tiers)).

The subset (145 of the 211 configs) checks:

- every safety invariant under every event model and TLS setting a full-tier config checks it under:
  main in `Main_RP`, `Main_RT`, `Main_CP`, `Main_CT` (and `Main_No*`); the design in
  `Fixed_Expire_RP`, `_CP`, `_CT`, `Fixed_Handles_R` (readiness with TLS) and `Fixed_Handles_C`; the
  writers frame rule in `Fixed_Acquire_RP` and `Fixed_Acquire_CP`;
- every negative control, by name, with its expected violation and trace steps: the design mutations
  (`MC_Buggy_*`), the mutations of main's constants (`MC_Buggy_Main_*`), the open defects of main
  (`MC_Defect_*`) and the limits (`MC_Limit_*`);
- every design witness, main's `Witness_Reuse` and `Witness_SlotReused`, and the witnesses of what
  `Main_No*` rule out (`Witness_NoD_*`, `Witness_Main8d50_*`);
- every temporal property under readiness without TLS: `EligibleKept`, `NextRead`, `EligibleWant`,
  `BodyEnds`, `SendEnds`.

Only the full tier checks (66 configs):

- liveness under completion and under readiness with TLS: `EligibleKept`, `NextRead` and
  `EligibleWant` under RT, CP and CT, and the design's `SendEnds` under CP and CT (a ReuseSpec or
  FairSpec run costs 10 to 35 s whatever its state count);
- the reachability witnesses of main other than `Witness_Reuse` and `Witness_SlotReused` (22 witness
  properties no subset config reaches have a full-only line);
- `Fixed_Expire_RT`, whose claims `Fixed_Handles_R` makes in the subset;
- the terminal send failure and the access log over TLS readiness (`Main_SendFail_RT`,
  `Main_AccessLog_RT`) and the access log on a completion loop (`Main_AccessLog_CP`): the subset
  holds every `Fail*` and `Log*` property over plaintext readiness (`Main_SendFail_RP`,
  `Main_AccessLog_RP`), and their controls and witnesses run with TLS and on completion;
- the former defect configs kept as main holds whose run takes over 14 s (`MC_Main_BodyStaysBody_CP`,
  `_CT`, `_RT`, `NextStaysNext_C`, `NoEarlyHead`, `NoInputLost`, `OneDispatch_C`, `PendingOwns`,
  `RecvOwn_ext`, `RecvOwn_feed`, `ReuseFramed_C`, `TokenOwn`): `MC_Main_CP` / `_CT` / `_RT` make
  their claims in the subset at smaller bounds.

The per-config runtimes in `tiers.txt` are notes: the configs carried over from 8d5075f3 keep the
times measured there, the configs added with the re-correspondence carry one run's wall time.

## Bounds and abstraction

Two messages on the first connection, one (no body) on a second connection of the slot; the first
body at most 2 units, the second at most 1; at most 2 suspensions per behaviour (1 in `MC_Main_*` and
the temporal configs); one slot; a head arrives whole; a TLS record boundary may fall between any two
units. Reuse is bounded by the messages. After `BodyStaysBody`, `NextStaysNext` or `NoEarlyHead` is
violated the behaviour stops (what follows has no meaning); after any other violation it goes on.
A body feed is one step: the units in hand are taken, then the callbacks' outcome is chosen (`Fed`).
A chunked body is fed one chunk per `on_data`, and a callback that suspends, selects an answer or
pauses ends the feed there (`Stops`): the units after it are kept (`kept`, the code's `body_kept`),
already accounted, and fed first by the resume that awaits the body, by the un-pause (`ExtResume`), or
by a read event that finds them (`ReadEvent`); input that arrives while the read is paused is kept the
same way (the paused arm of `BodyIn`). A stop falls only between two units of one body: the terminal
chunk has no `on_data`, so the unit that ends a body is never the one a stop follows. The
Content-Length parser hands a read to one `on_data`, so it has no stop. The witnesses
`MC_Witness_StopSusp`, `_StopPaused` and `_StopAnswered` reach a kept rest after a suspension, a pause
and an answer. A paused readiness read holding kept units still receives behind them (into `kept`, as
the paused arm of `BodyIn`), and with no room left looks at the connection: a reset (which a
registration with no interest still reports) then ends it at once; a FIN is left to the read deadline. That end is a `Die` step, which the model enables in any state; which reader
notification follows (`on_error`) is not modelled.
When the on_data that carried a Content-Length body's last unit stops delivery, the parser's end
of message reaches the connection (`kl_internal_http_request_body_complete`), which owes `on_complete` (`ow`,
the code's `body_complete_owed`) instead of running it (`Owed`); the resume that awaits the body or
the un-pause delivers it once (`Deliver`), and a plain route's handler runs then. `Owe` is the design
choice: main defers; `MC_Buggy_OweNow_NoCompleteWhileStopped` runs it at once and fails
`NoCompleteWhileStopped`, `MC_Buggy_OweDrop_OwedNotLost` never delivers it and fails `OwedNotLost`.
Which terminal callback a reader then gets on teardown (on_cancel's destroy only, a cut's on_error)
is not modelled: `nt` counts on_complete only, and the tests check the rest.
`SendProgress` may run whenever the state is SENDING, which is more than readiness arms: an
over-approximation that adds no violation an armed event could not reach. A frame that re-enters the
connection's drive is modelled for one case, `NestedDrive`; `ParserGap` is an assumption test, not the
code's parser.
Fairness: the loop's own deliveries only. Nothing for the peer or a suspended op (its deadline is
optional), so there is no liveness claim for a suspension.

## Not modelled

HTTP/2 and WebSocket; lwIP and EFI backends (they share `completion_http_server.c` but their provider
semantics are not checked); the PROXY header, the handshake; a byte-level parser, trailers, the header
size limits; empty lines between requests (dropped by `conn_note_overrun`); a graceful drain (it only
ends keep-alive); the linger and the discard's bounds; more than one slot or server; interim output;
callbacks running in an output frame (`comp_tls_on_write`, `async_stream_progress`) that end the
request and return into it: the code checks the release generation or the suspension there
(`completion_http_server.c:1424`, `1433`, `async.c:227`, `236`). Review found no order in which the request could
also be reused before they return, because what the callback wrote is still queued: source-inferred.

## Response commit

The response-commit contract (`kl_http_response_committed`, `docs/contracts/streaming.md`, "A
committed response refuses every change") asks three things of every response lifetime. This is
what the TLA+ models check of them, and what is left to the tests. HTTP/2 streams are
`server_teardown`'s (its [HTTP/2 stream response commit](../server_teardown/README.md#http2-stream-response-commit)).

**What is modelled here.** `Commit = "main"` adds the response commit of the request in progress to
this model; `Commit = "off"` (every other config) leaves it out, with every field constant and no
setter step, so those configs' state spaces and verdicts are unchanged.

- *The commit* (`Mark`): the answer is driven (`Drive`, entering SENDING: the readiness send
  assembles the head, in `kl_internal_http_response_build_iovec` or the file head of
  `kl_internal_http_response_send_driven`, and a completion loop posts what it assembled), a stream is begun
  (`Resp`: `kl_http_response_begin_stream` and the wrappers), `ExtSend`
  (`kl_http_request_send_response`) hands the answer over, or the application sends the response
  itself (`AppSend`: `kl_http_response_send` on readiness, from a frame or not). `com` is
  `kl_http_response_committed`. See "The commit point" below.
- *The setters* (`AppSet`): `"cfg"` stands for the status, a header, a buffered body setter,
  `kl_http_response_enable_drain` and a begin's configuration (a bounded version `cv`); `"file"` for
  `kl_http_response_file` (`fo`: the response holds a file body; `rel`: descriptors it closed; `tk`:
  descriptors it took from the caller). The step is enabled whenever the slot holds the response and
  the free has not ended, from any caller: a frame, a token, a kept pointer. That over-approximates
  where an application can reach the response, which only strengthens the check.
- *The lifetime boundaries*: `Reuse` (`conn_keepalive_reset`, which resets the response with
  `kl_http_response_reset`) and `Release` (the slot's next connection: `kl_http_response_free`, then
  `kl_http_response_init` in `conn_init_response`) start a fresh lifetime: every commit field is
  cleared, and `pc` records that the previous one ended committed.
- *Transport failure*: `Closed` and `Closed0` (a peer's end, a timeout, a body error, a cancel: `Die`,
  `EndConn`, `CancelOp`, `BodyTimeout`, `BodyError`) keep the commit.

| Property | Invariant | Holds in | Non-vacuity (expected violated) |
|---|---|---|---|
| (a) the configuration is immutable once committed | `ConfigFrozen` (`com => cv = cs`) | `MC_Main_Commit_RP` (subset), `MC_Main_Commit_CP` (full) | `MC_Buggy_CommitNoGate_ConfigFrozen`: a setter that ignores the commit |
| (b) commitment is monotonic within one lifetime | `CommitMonotone` (`wasc => com`; `wasc` is cleared only at a lifetime boundary) | the same | `MC_Buggy_CommitUnmark_CommitMonotone`: the connection's end clears the commit |
| (c) a refusal transfers and releases no ownership | `OwnershipKept` (`com => <<fo, rel, tk>> = os`) | the same | `MC_Buggy_CommitRelease_OwnershipKept` (a refused file setter closes the response's descriptor), `MC_Buggy_CommitTransfer_OwnershipKept` (it takes the offered one) |
| (d) a head the application writes is committed when it is written | `HandoffCommitted` (no `handed_uncommitted` event: `AppSend` marks; `Drive`, `Resp` and `ExtSend` apply `Mark` by construction) | the same | `MC_Buggy_CommitNoMark_HandoffCommitted`: the direct send writes the head without marking it |

Limits of the extension. The commit configs set `HeadReq = FALSE` and `Tls = FALSE`, so neither a
HEAD response nor TLS is modelled with the commit. A begin is one atomic step in the model (`Resp`),
and the code now matches that atomicity at the commit level: a begin either commits the response (it
succeeded, or it failed after any byte of its head may have left, and the response is then committed
and failed, which the model's commit followed by the connection's end stands for) or commits nothing
and leaves the status and headers as they were (`begin_failed`, `http_response.c`; the model's `Resp`
not taken; the response then stays a stream whose head never went out, with no stream error, so
with no fallback body the connection closes
rather than send an empty answer, a difference below the commit that the model does not represent).
What the model does not see is the bytes: that the peer then gets only the partial head
is checked by the tests (`begin_fail` in `test_http_response_commit.c`).

**The commit point.** The model commits where the code does, within an access authority (below). The
code's commit points on HTTP/1.x (`docs/contracts/streaming.md`, "Committed when") and the model's:

| Code | Model |
| --- | --- |
| the server's send after the frame that selected SENDING: on readiness the same transition calls `kl_internal_http_conn_on_writable` (the batch's "immediate send", `kl_internal_async_drive_readiness` after a resume), whose `kl_http_response_send` assembles the head (`kl_internal_http_response_build_iovec`, or the file head of `kl_internal_http_response_send_driven`: `head_committed`) before it writes; on a completion loop the driver assembles it for the posted send | `Mark` in `Drive`, in the step of the frame that answered (`Answer`), `FrameEnd`, or a timeout's drive |
| a begin (`kl_http_response_begin_stream`, SSE, compressed streaming): `headers_sent` once the head is written or queued | `Mark` in `Resp` (a frame's answer, `ExtStream`) |
| the application's own `kl_http_response_send`, readiness only (a completion loop refuses it: `kl_internal_http_comp_owns_output`): from a handler, a reader callback or an `on_resume` before the frame returns (it may then still suspend or park), or from outside a frame through a kept pointer | `AppSend`: `Mark` with no other change, enabled from the head's dispatch until the response is reset or released (`res_has_wire`), in BODY, SENDING, SUSP or DRAIN |
| `kl_http_request_send_response` outside a frame (a design that admits it, `WriteFrame = FALSE`; main refuses it) | `Mark` in `ExtSend` |

Until this revision the model had only the first, second and fourth: a handler that sent its
response itself and then suspended (or a reader callback that did and parked) left the model's
response uncommitted while the code's was committed, so a setter there was accepted in the model and
refused by the code, and the model checked less than the code enforces. `AppSend` closes that: every
code commit point within an access authority (a frame of the request, its suspension's token, or a
pointer kept while the connection is in BODY, SENDING, SUSP or DRAIN) is a model commit point. A send
through a pointer kept past the connection's end (CLOSED, before the release) is outside every
authority the model grants, and the model has no step for it. `W_DirectSend` (committed with no stream begun while the
body is read or the request is suspended, a state only `AppSend` reaches) shows it is used.

The model does not commit earlier than the code anywhere it matters. `Drive` marks the response when
the frame's transition enters SENDING, and on readiness that transition's send assembles the head at
once; on completion the driver assembles it for the post in the same transition. One corner differs:
a file head that cannot be assembled (`res_file_size_ok` fails, before `head_committed` is set) is not
committed in the code, and its connection is closed in the same transition (`kl_internal_http_conn_on_writable`:
a send of -1 is CLOSED), so no setter can observe the difference; the model marks it and leaves the
end to `Die`. An in-frame `kl_http_request_send_response` followed by a setter in the same frame is
accepted in the code (the head is assembled only when the frame returns); in the model the frame is one
step, and the same configuration is reached by an `AppSet` before it, the commit following in the
frame's step.

Witnesses: `MC_Witness_CommitRefused` (a setter is refused: the refusal is reachable, so the
invariants are not vacuous for want of a late setter), `MC_Witness_FreshAfterCommit` (after a
committed lifetime, the next one takes a setter: the lifetime boundary is reachable and resets the
commit) and `MC_Witness_DirectSend` (the application's own send commits the response before any
drive). The commit configs use `MaxBody = 1` and `SlotReuse = TRUE`, so both boundaries occur.

Enforcing code for each transition the spec forbids: a setter on a committed response is refused by
`kl_http_response_committed` at the top of `kl_http_response_status`, `kl_http_response_header`,
`kl_http_response_body_borrow`, `kl_http_response_body_copy`, `kl_http_response_file`,
`kl_http_response_json`, `kl_http_response_error`, `kl_http_response_body_compress`
(`http_compress.c`), `kl_http_response_enable_drain` and `kl_internal_http_response_stream_can_begin` (every
begin), each before it changes anything; nothing clears `headers_sent`, `send_offset` or
`head_committed` but `kl_http_response_reset`, `kl_http_response_free` and `kl_http_response_init`.

**A send that fails on its transport.** `docs/contracts/streaming.md` ("A send that fails on its
transport is terminal") asks that a buffered or file response whose send fails on its transport is
failed for the rest of its lifetime, never completed, never logged as sent and never followed by a
reuse, that its connection end with no close_notify on a failed TLS session, and that the slot still
retires. The `Commit` values `"failmain"`, `"failnosticky"`, `"failnotify"` and `"failnomark"` are
`"main"` plus this step (`SendFail` is `"off"` for every other value, with `fe`, `tf`, `pf` and `ss`
constant, so no other config's state space changes).

- *The failure* (`AppSendFail`): the application's own `kl_http_response_send` of a buffered or file
  response fails on its transport (over TLS on any session failure or a WANT_WRITE spin given up,
  over plaintext part way), from a frame or not, while the response is bound to the wire (BODY,
  SENDING, SUSP, DRAIN; no stream begun), on readiness only. It commits (`Mark`) and records the
  failure (`tf`: `res_send_failed` in `http_response.c` sets `stream_error`, and on TLS
  `kl_internal_http_conn_res_tls_failed` marks the connection with `kl_internal_http_conn_tls_failed`); `fe` is the
  ghost that the failure happened. Over TLS it also marks the connection (`ss`: the
  `kl_internal_http_conn_tls_failed` mark, `tls_failed` and `tls_shutdown_sent`, kept per connection until the
  release). A completion loop refuses the application's send, and its own
  driver closes the connection on a failed encryption, so it has no later send to guard; a failure of
  the server driver's own send is `Die` (the connection ends; with the access log modelled, the
  release logs it FAILED: below).
- *The driver after it*: a send of a failed response returns -1 (`stream_error` checked first in
  every branch of `kl_internal_http_response_send_driven`) and the connection closes
  (`kl_internal_http_conn_on_writable`: CLOSED): `FailEnd` in `Drive` and `SendProgress`, never `Finish`
  (`conn_send_complete`, which logs the response and decides reuse). No begin is taken on a failed
  response (`Answers`, `ExtStream`: it is committed, so `kl_internal_http_response_stream_can_begin` refuses).
- *Close_notify*: a release (`Release`, `FreeEnd`) sends it when the connection is not marked
  (`SendsNotify`: `~ss`, as `kl_internal_http_conn_release` and `kl_internal_http_conn_pool_free` call `tls->shutdown`
  only if `tls_shutdown_sent` is clear or the alert is pending); `Notify` tags it when the session's
  write failed (`fe`). So the property depends on the failure marking the connection: the
  `"failnomark"` regression (the mark dropped, as a path that fails the session without
  `kl_internal_http_conn_tls_failed`) and `"failnotify"` (the release ignoring the mark) both reach it.
- *The lifetime boundaries* (`Reuse`, `Release`) clear `fe` and `tf`; `Release` records `pf`.

| Property | Invariant | Holds in | Non-vacuity (expected violated) |
|---|---|---|---|
| terminal failure is sticky for the response lifetime | `FailSticky` (`fe => tf`) | `MC_Main_SendFail_RT`, `MC_Main_SendFail_RP` | `MC_Buggy_SendFailNoSticky_FailSticky` |
| a failed response is committed | `FailCommitted` (`tf => com`) | the same | not a separate control: `AppSendFail` applies `Mark` by construction; `tf` is reached (`MC_Witness_FailRetired`), so the invariant is not vacuous |
| a failed response never completes or is logged as delivered | `FailNotDelivered` (no `failed_delivered`: `Finish` with `fe`) | the same | `MC_Buggy_SendFailNoSticky_FailNotDelivered`: the failure is not kept and the driver resumes the response |
| a terminal transport failure prevents reuse | `FailNoReuse` (no `failed_reused`: `Reuse` with `fe`) | the same | `MC_Buggy_SendFailNoSticky_FailNoReuse` |
| no close_notify on a failed session | `FailNoNotify` (a release with `SendsNotify` after `fe`) | the same | `MC_Buggy_SendFailNoMark_FailNoNotify` (the failure does not mark the connection), `MC_Buggy_SendFailNotify_FailNoNotify` (the release ignores the mark) |
| retirement stays possible after the failure | witness `W_FailRetired` (failed, released, the slot's next connection) | `MC_Witness_FailRetired` (expected violated: reachable) | |

Which properties carry content. `FailNotDelivered`, `FailNoReuse` and `FailNoNotify` are
consequences checked over every interleaving of the failure with the rest of the connection's life
(a frame, a suspension, a resume, a timeout, the release and the next connection): each depends on a
separate mechanism (the driver refusing a failed response, `Finish` never reached; the reuse
decision only in `Finish`; the connection mark checked at the release), and each has a control that
removes that mechanism. `FailSticky` and `FailCommitted` restate the mechanism itself (`AppSendFail`
sets `tf` and applies `Mark`; nothing clears them inside a lifetime): they guard the model against
an edit that would clear them, and their controls show they are not vacuous, but they add no
consequence of their own.

Assume-guarantee. The model assumes what the code's tests establish: that a TLS session which failed
a write takes no further write and sends nothing on shutdown (the `KlTls` write contract in
`include/keel/tls.h`, enforced by the adapters' sticky failure and tested with real mbedTLS and
OpenSSL sessions in `integrations/tls/*/tests/tls_e2e.c`); the model guarantees on top of it that
Keel itself issues no later send, completion, log or reuse for the failed response. The byte-level
consequences (what the peer decrypts, a file body's `file_offset` equal to what the transport took)
are the tests' (`send_fail` in `test_http_response_commit.c`, `test_tls_integration.c`, the adapters'
`tls_e2e.c`). Limits: the failure is the application's direct send on readiness; HEAD
(`HeadReq = FALSE`) and a stream's failure are not part of this extension (a begin's failure is the
commit section above).

**The access log** (`KlHttpAccessLogFn`, `docs/contracts/streaming.md`). Every HTTP/1.x response
whose head was committed is logged exactly once, with the committed status and an outcome
(COMPLETED: the transport accepted all of it; FAILED: committed, not completed); one never committed
is not logged. The `Commit` values `"logmain"` (the code) and `"logdouble"`, `"loguncommitted"`,
`"logokfail"`, `"logfailfinish"`, `"lognoreset"`, `"logskipend"` (one regression each) are
`"failmain"` plus the log (`LogOn`; `al`, `lg` and `lo` are constant for every other value, so no
other config's state space changes).

- *The entry* (`Log`: `conn_log_access`): written only for a committed response (`com`:
  `kl_http_response_committed`) not yet logged (`al`: the per-request `access_logged`), and it sets
  `al`. `lg` (ghost) counts the lifetime's entries, `lo` the last outcome.
- *The driver's finish* (`FinishLog` in `Finish`: `conn_send_complete`, `conn_finished_outcome`):
  COMPLETED, unless the response failed (`tf`: `stream_error`) or is a stream left without its end
  (`resp = "open"`, not a HEAD answer): FAILED. The code's third case, output still pending in the
  drain at the finish, is defensive and not modelled (the model has no drain): no driver is known to
  reach the finish with output pending, and no test reaches it either (a mutant that drops it
  survives); it only keeps an unknown from reading as delivered.
- *The connection's end* (`EndLog` in `Closed`: the release's first call, `kl_internal_http_server_conn_release`
  -> `kl_internal_http_conn_log_ended`): FAILED for a committed response not yet logged. `Closed` is every
  end of the connection: `Die` (peer, timeout, the driver's failed send), `CancelOp`, `FailEnd`,
  `EndConn` after a finish (logged already, so nothing). An upgrade (`Upgraded`, `Closed0`) writes
  nothing, as `kl_internal_http_conn_log_ended` skips WEBSOCKET and HTTP2 states; it happens at the dispatch,
  before any commit.
- *The release's last call* (`AgainLog` in `Release`): finds the entry written. On a completion loop
  this is the deferred release from the last completion (the code's second call); on readiness it is
  the same call as the end, an over-approximation that adds one more log attempt.
- *The free* (`FreeLog` in `FreeEnd`: `kl_internal_http_conn_pool_end_sessions`): FAILED for a committed
  response still in flight. The model's free cancel pass (`CancelOp` while `ph = "cancel"`) closes a
  suspended connection, so its entry is written there; in the code `kl_internal_async_cancel_all` leaves the
  slot SUSPENDED and the entry is written by the session-end pass after it. Both are inside the free,
  before the event context is freed; the order against the other teardown steps is
  `server_teardown`'s (its access log section).
- *The lifetime boundaries* (`LogLifetimeEnd` in `Reuse`, `Release`): a committed response must have
  its entry by then (`log_missed`); `lg` and `lo` start over. `al` does not: the code clears it only
  at the next head's `conn_init_response` (`HeadIn`).

| Property | Invariant | Holds in | Non-vacuity (expected violated) |
|---|---|---|---|
| at most one entry per response | `LogOnce` (no `log_twice`) | `MC_Main_AccessLog_RP` (subset), `_CP`, `_RT` (full) | `MC_Buggy_LogDouble_LogOnce`: the release's last call ignores `access_logged` (trace `SendDoneC Release`) |
| only a committed response is logged (no invented status) | `LogCommitted` (no `log_uncommitted`) | the same | `MC_Buggy_LogUncommitted_LogCommitted`: the release logs an uncommitted response |
| COMPLETED never for a failed send | `LogOkNotFailed` (no `log_ok_failed`) | the same | `MC_Buggy_LogOkFail_LogOkNotFailed`: the release reports a response whose TLS send failed COMPLETED |
| FAILED never for a response the driver completed | `LogFailNotCompleted` (no `log_fail_completed`) | the same | `MC_Buggy_LogFailFinish_LogFailNotCompleted`: the finish reports FAILED |
| logged iff committed, by the time the lifetime or the connection ends or the free is done | `LogAtEnd` (no `log_missed`; CLOSED or done with `com` implies `lg >= 1`) | the same | `MC_Buggy_LogNoReset_LogAtEnd` (`conn_init_response` does not clear `access_logged`: the next request's response is never logged), `MC_Buggy_LogSkipEnd_LogAtEnd` (neither the release nor the free logs) |
| reachable | witnesses `W_LogFailedSend` (a failed TLS send logged FAILED), `W_LogInFree` (the free logs a response in flight), `W_LogDeferred` (a completion end logs with an operation still posted), `W_LogSecond` (a kept-alive connection's second response logged) | `MC_Witness_LogFailedSend`, `_LogInFree`, `_LogDeferred`, `_LogSecond` | |

`LogOkNotFailed` and `LogFailNotCompleted` together are outcome correctness for what the model can
tell apart: a response the driver finished (`Finish`) and one whose connection ended under it. The
code also reports COMPLETED at the release for a readiness response that a handler's own send had
already put out whole (`conn_response_transmitted`); the model's `AppSend` commits without tracking
how much went out, so it logs FAILED there. That refinement is left to the tests
(`access_log.a_response_sent_whole_before_the_connection_ends_is_completed` in
`tests/protocols/http/test_http_access_log.c`), as are `body_bytes`, the status value, HTTP/2 and
WebSocket (never logged), and the callback's arguments being readable (ASan runs of that suite).
The finish's pending-output case is checked by neither (defensive code, above). Bounds: `MaxBody = 0` for the three main configs (the log points do not
depend on the body's framing; the body paths are the other configs'), `SlotReuse` and `Teardown`.

**What the other models cover.** None of them models the response's configuration:

- `server_teardown` models an HTTP/2 stream's close notification (`streaming`, `stream_ended`,
  `kl_internal_http_response_stream_closed`) and, with `Commit` other than `"off"`, each stream response's
  commit over its lifetimes: (a) to (c), the hand-off committed, and a failure final, with delivery
  and terminal failure kept apart from the commit (its
  [HTTP/2 stream response commit](../server_teardown/README.md#http2-stream-response-commit));
- `h2_linger` is connection-level (the session's end and the linger);
- `slot_pool` models the slot's `conn_init_response` (the boundary `Release` stands for here) and
  the pool's credits, not a commit;
- `comp_conn` and `completion_retire` model a completion connection's posted operations (one send,
  a sendfile or splice, in flight) and the retirement of their buffers; the descriptor a zero-copy
  file send reads is the response's, and that a refused setter never closes it is property (c);
- `async_op` and `dispatch_carry` model suspensions and the carry pass.

**What is left to the tests** (`tests/protocols/http/test_http_response_commit.c`,
`tests/protocols/http2/test_http2.c`):

- *HTTP/2*, beyond what `server_teardown` checks: a HEAD stream, TLS, the h2c upgrade's stream 1,
  and the session-level failure as a cause (see its section).
- *Accepted output is not disturbed* (the fourth refusal property): the model has no bytes; the tests
  check the outbound buffer, the sink and the exact wire bytes.
- *Field-level immutability* (status, header bytes, body pointer and owned bytes, the whole struct):
  the model abstracts the configuration to a version; the tests compare the response byte for byte.
- *Header ownership* (docs/contracts/streaming.md, "Header ownership"): which header lines a body
  setter derived and which are the application's (`hdr_derived`), a body replacement removing only
  the previous body's derived lines, an application value taking precedence, the refused framing
  and Content-Encoding cases, and a -1 leaving the whole previous configuration (lines, marks, body,
  owned body, descriptor). The model abstracts the configuration to a version (`cv`): a setter on a
  mutable response is one `cfg` step that changes it, a refused one changes nothing, so the change
  adds no state, transition or refusal to it. The tests hold it:
  `tests/protocols/http/test_http_response_headers.c` (HTTP/1.x wire, provenance, allocation
  failures at each allocation of the setters and the begins it exercises, begin undo, router
  inspection) and
  `tests/protocols/http2/test_http2_response_headers.c` (the HTTP/2 submission, the h2c carry).
- *A completion loop's committed buffered and file states* are tested at unit level only (a direct
  `kl_internal_http_response_build_iovec` call), never at server level after the driver has posted the send:
  that would need a hook into the completion driver.
- The narrower duplicate `conn_head_committed` (`http_connection.c`, headers_sent and send_offset
  only, for keep-alive decisions) is not modelled as a commit; unifying it with the predicate is
  deferred.
