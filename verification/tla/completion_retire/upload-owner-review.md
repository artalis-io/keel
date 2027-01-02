# Async upload continuation: scoped owner correspondence

Reviewed source tree `04cfcde6e9ecc688f695d447f1a089ec99293d33` against
`0cb405a3637b4daa91cd93047d72f052a6d9d3f5`. This is the MAIN-based upload-work-budget
change, without the experimental buffer-admission facade or later client branches.
The runtime source has SHA-256
`79d38f1f614b435ddcedad0e7d6fa25d4e5bca686ca27431e2f54a6e495bc9a2`
(the evidence packet records the actual digest and exact function projections).

This review justifies keeping the existing completion-retirement model unchanged
for this one source-file edit. It does not extend that model into a proof of
upload fairness, serializer byte conservation, producer behavior, HTTP response
ordering, or general client timer-memory lifetime. Those require the separate
upload model and runtime controls.

## Modeled owner obligation

`CR_IoUring.FdInvalidate` permits a live-loop owner to close a queued connecting
descriptor only after `WatcherDel` (`wdead[o]`). `WatcherDel` requests cancellation
before detaching that connect watcher; the io_uring cancellation neuters an
unconsumed SQE. `DelImpliesCancel`, `NoDispatchToDetached`, `QueuedStayInert`, and
`NoStaleOwnerClose` check these effects under the model's declared backend and
environment assumptions. The alternative teardown branch still requires the
existing teardown hook. The backend post, cancel, kernel-access, completion,
retirement, retention, record/token identity, and slot-release actions are
unchanged by the upload patch.

The cited client seams are `client_drop_connect_fd` and
`client_release_transport`. Both keep `kl_watcher_del` before `kl_sock_close`.
Their normalized C tokens are identical to the baseline. The latter remains the
single transport release helper for successful completion, ordinary/deferred
error, cancellation, and free. All those terminal functions, native-completion
connect helpers, racing-connect callbacks, deadline callbacks and timer-cancel
helpers also have identical normalized tokens. The `CONNECTING` arm of
`async_on_event` is independently token-identical; its changed upload arms do not
alter a connecting operation's result acknowledgment or watcher ownership.

## Changed caller domain

`cli_recv_continue` now resumes `SENDING`/`SENDING_STREAM` as well as `RECEIVING`.
It clears its consumed timer ID before dispatch, refuses paused or
failure-deferred work, and dispatches neither `CONNECTING` nor `DONE`.
`async_handle_upload` shares a local work budget across upload phases and leaves
an already-owned continuation in charge. `cli_upload_work` can schedule only the
existing `recv_timer`; it neither posts a completion operation nor owns an fd,
backend record, `KlCompLife` token, or extra transport buffer. A timer callback
can reach the existing terminal helpers, but it introduces no direct descriptor
close or new connect-post path.

A timer's borrowed client pointer is a separate lifetime obligation. The reviewed
source preserves its closure as follows:

| Path | Cancellation before storage/transport retirement |
| --- | --- |
| Success | `async_complete_success` cancels deadline/done/recv timers before `client_release_transport`, parser/request cleanup and the user callback. |
| Ordinary error | `async_complete_error` cancels deadline/done/recv timers before the same release and user callback. |
| Deferred connect-frame error | It cancels the deadline and recv timer before reserving its existing deferred-error callback; the subsequent error path closes ownership before user free. |
| Deadline | `he_on_deadline` cancels the connect operation and enters the same error path. |
| Explicit cancel | `kl_http_client_cancel` cancels done/recv/deadline/connect work before releasing the descriptor and setting `DONE`. |
| Free | `kl_http_client_free` cancels an in-flight request, cancels done/recv again, and only then frees response/parser/client storage. |

These functions are unchanged in tokens. The timer callback clears `recv_timer`
before calling the upload handler, so a newly yielded timer receives its own ID;
terminal cleanup cancels that new timer too. If scheduling fails,
`cli_upload_work` calls the existing error helper, returns1, and every new call
site immediately returns without accessing a potentially user-freed client.
The callback itself performs no access after the upload/receive call. The event
loop runs these callbacks serially; no concurrent provider-thread cancellation
assumption is added.

This is a reviewed caller-domain argument, not an assertion that timer creation
or upload progress is an unobservable step in every higher-level client model.
The retirement model does not encode `recv_timer`, its allocator failure,
producer invocation counts, or upload scheduling. Its result is conditional on
the unchanged owner-release seams and this separately reviewed cancellation
closure. In particular, completion-retirement TLC cannot prove the new upload
quantum prevents CPU monopolization.

## Verification scope

All141 existing completion-retirement configurations, including negative
controls, witnesses, backend refinements and explicit limitation cases, are run
with their original bytes/bounds/properties. No `.tla`, `.cfg`, tier identity,
coverage row, trace requirement or fairness assumption changes. A named expected
counterexample is an expected model verdict, not a production passing test or
native backend qualification. Raw run statistics, exact Java argv, pinned jar
hash, state counts, depths and counterexamples live in the qualification packet.
This document and the narrow model-sync note do not claim global source
refinement or close unrelated server/client correspondence gaps.
