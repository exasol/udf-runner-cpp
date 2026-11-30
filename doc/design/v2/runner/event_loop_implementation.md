# EventLoop Implementation Design

## Scope and dependency assumptions

This design addresses [#160](https://github.com/exasol/udf-runner-cpp/issues/160). It describes the intended
implementation beneath the [background-thread contract](background_thread_design.md). The scheduler owns readiness
waits; `EventLoop` owns transport progress. The existing implementation and the two dependency PRs do not yet provide
all of the interfaces sketched here.

The dependency baseline is [PR #130](https://github.com/exasol/udf-runner-cpp/pull/130) at `ecdd6e0`, including its
review comments through November 30, 2026, and
[PR #147](https://github.com/exasol/udf-runner-cpp/pull/147) at `5b487d7`.
The design uses these integration assumptions:

- Context receives unsliced record batches and computes the total serialized buffer size by summing column-buffer
  sizes. Context sends that total and its consumed admission budget with the batch. It does not scan rows or pass a
  `row_buffer_bytes` vector. `RecordBatchSendQueue` computes row sizes while selecting slices, as requested in
  [the row-sizing review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740417035) and
  [the unsliced-input review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740648156).
- Batch ownership crosses the queue through `ArrowArrayWrapper`, then through `RecordBatchWrapper` internally,
  following [the wrapper review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740365757).
- Both wrappers keep `MessageBufferReleaser` alive for their owned buffers. This is the agreed assumption for #147;
  its current `MemoryPoolOwner` sketch is not the final ownership shape used here. Conversions remain free functions
  in the Arrow bridge, and the core API exposes no Arrow C++ symbols.

The [low-level protocol](../protocol/low_level/protocol.md) and
[data-stream rules](../protocol/low_level/data_stream.md) remain authoritative for wire behavior. Frame-size limits,
first-batch credit exceptions, schema order, and close semantics come from those documents. Scheduling and lifetime
choices below are runner implementation policy.

## Transport components

`EventLoop` coordinates five scheduler-side components. The I/O cursors retain progress across readiness turns;
the encoder and decoder handle wire conversion without doing socket I/O:

| Component | Responsibility | Owns |
| --- | --- | --- |
| `OutboundMessageSelector` | Returns the next eligible logical message or row-aligned batch slice to send | Per-stream control lanes, `SendReadyCallQueue`, and per-call send queues |
| `WireMessageEncoder` | Converts a message builder or selected batch slice into one complete wire transmission | Temporary conversion state; transfers encoded storage and buffer owners to `ActiveTransmission` |
| `ActiveTransmission` | Continues a partially written wire transmission | Length prefix, serialized frame, inline-buffer owners, segment index, and byte offset |
| `IncrementalReceiver` | Continues a partially received wire message | Prefix/frame/buffer cursor, allocator, decode plan, and unpublished inline buffers |
| `WireMessageDecoder` | Verifies a complete frame, plans its inline buffers, and converts the complete input into an inbound message | Temporary conversion state; transfers verified frame and buffer ownership to the inbound message |

![EventLoop transport components](event_loop_components.svg)

[Mermaid source](event_loop_components.mmd)

The component diagram shows data flow; `EventLoop` invokes the components and owns `ActiveTransmission`. The
selector does not call the encoder or access the active transmission.

The selector chooses only between complete wire transmissions. It may let a queued control message pass unsent
batch slices, but it never interleaves bytes from two frames. The encoder and decoder do not access the socket, and
neither I/O cursor chooses another message. This separation makes short socket operations independent of call
scheduling.

## State and thread access

An event loop serves one connection. Its scheduler-side state has one active executor at a time, including under a
future thread-pool scheduler. Context-facing operations run concurrently on the single Context thread. Neither side
reads the other's mutable transport or dispatch state directly.

| State | Owner and access |
| --- | --- |
| Connected nonblocking `socket::Socket` | Loop; scheduler thread only |
| `IncrementalReceiver`, its decode plan, and current message allocator | Loop; scheduler thread only |
| `WireMessageDecoder` | Loop; scheduler thread only; no persistent per-message state |
| Per-call transport state and `OutboundMessageSelector` | Loop; scheduler thread only |
| `WireMessageEncoder` and `ActiveTransmission` | Loop; scheduler thread only |
| Outbound waitable SPSC queue | Context produces; scheduler consumes |
| Inbound blocking SPSC queue | Scheduler produces; Context consumes |
| Staged inbound message and observed terminal result | Loop's Context-facing endpoint; Context thread only |
| Shutdown request and earliest requested deadline | Synchronized request slot, with its own notification fd |
| Allocator pool | Context owns it and keeps it alive until loop execution has ended |

`BackgroundThreadImpl` forwards Context-facing calls; staging belongs to the loop's Context-facing endpoint so direct
pool scheduling has identical behavior. It is not shared with the scheduler-side decoder.

Per-call transport state consists of selector-owned outbound state (schema, batch send queue, and pending logical
messages) and loop-owned inbound schema state. It holds no worker `Call` object. Context retains the authoritative
worker-facing registry and stream validation described in [stream management](stream_management.md). Transport state
is created for a locally accepted opening message or a validated peer opening message and is retired on close. Late
frames are still fully consumed to preserve framing, but do not recreate retired transport state or replenish its
credit.

## OutboundMessageSelector and SendReadyCallQueue

`OutboundMessageSelector` owns the outbound state for each active call: its announced schema, pending control fields,
one `RecordBatchSendQueueInterface`, and close state. It also owns the stream-0 FIFO and `SendReadyCallQueue`. These
objects run only on the scheduler side. The selector holds no worker `Call`, does no socket I/O, and returns at most one
frame's logical contents per selection. `EventLoop` calls `WireMessageEncoder` with the returned selection, owns the
resulting `ActiveTransmission`, and drives its writes. It finishes that transmission before asking the selector for
another selection.

### Admission and credit

The loop drains the cross-thread outbound queue in acceptance order and passes each builder to the selector. A call
builder is decomposed into its control fields and optional unsliced batch. A `DataSchema` in that builder establishes
the outbound schema before the selector imports its batch. The selector imports the batch's
`ArrowArrayWrapper` using the call's outbound schema and transfers the resulting `RecordBatchWrapper`, the Context's
reported total serialized buffer bytes, its consumed admission budget, and the group-end flag to that call's
`RecordBatchSendQueueInterface::enqueue_batch()`. The queue, not the selector or Context, computes row sizes while
selecting slices. It owns peer credit, batch debt, the first-batch credit exception, and row-aligned slicing, as
assumed from [PR #130](https://github.com/exasol/udf-runner-cpp/pull/130). The wrapper and slice retain their buffer
releaser through queueing, encoding, and partial writes.

For a verified inbound budget on an active call, the loop calls the selector's `add_peer_credit()`. The selector calls
that call's `RecordBatchSendQueueInterface::add_send_budget()` and returns its debt-reconciled allowance. The loop
publishes that allowance to Context with the corresponding inbound message, after the credit has been applied to the
queue. It neither publishes a raw grant nor applies a grant for a retired call. `available_budget()` is the queue's
admission-accounting value; it is not a test for whether its next slice is sendable. The
[data-stream rules](../protocol/low_level/data_stream.md#send-budget-and-resetrow_id) govern credit and the first
batch; [stream management](stream_management.md) governs call identity.

### Pending control ownership

`CallOutboundState::pending_controls` is the owning FIFO for a call's unsent control fields. Admission moves fields
from the accepted builder into entries in this FIFO; it does not put them in `RecordBatchSendQueueInterface` or
`SendReadyCallQueue`. Each entry retains its admission order, whether it is independently sendable or must accompany
a particular batch slice, and the identity of that batch when applicable. A close-bearing composite builder can
produce an opening/schema entry for its first slice and a terminal entry for its final slice. A control-only
`CloseCall` remains in the FIFO until all earlier batch markers are finished.

The send queue owns the actual record batches. A small FIFO of batch markers beside it records each logical batch's
admission order and remaining row count. When `dequeue_slice()` returns a slice, the selector updates the front
marker; this identifies the first and final slice, including a zero-row batch, without copying or retaining a second
batch. The selector moves an eligible control entry into `SelectedOutbound` only when it selects the corresponding
frame. The selected entry then remains owned by the encoder or `ActiveTransmission` until the frame completes or the
connection aborts.

Stream-0 control builders have their own selector-owned FIFO. `SendReadyCallQueue` stores call IDs with membership
bookkeeping to avoid duplicates; it never owns a control message or a batch.

### Selection and ordering

Stream 0 is a FIFO with priority over ready call streams. Each call preserves FIFO order among its control fields and
among its logical batches. The selector may send independent `Payloads`, `Reset`, `next_send_budget_in_bytes`, or an
`Error` without `CloseCall` before unsent slices of an earlier batch on the same call. It never passes an earlier
unsent `OpenCall` or `DataSchema`, selects a later batch before an earlier batch finishes, or sends `CloseCall` before
the call's earlier batch slices. Thus a later independent control may appear between two wire slices of a logical
batch; a terminal field cannot. This is scheduling policy within the protocol's ordered outbound direction, not a
change to the [wire close rules](../protocol/low_level/protocol.md#close-semantics).

For a builder containing both control fields and a batch, independent nonterminal fields accompany its first slice
when that slice is ready, or form a control-only frame if the batch is blocked. `OpenCall` and `DataSchema` accompany
the first slice or form a preceding control-only frame. A close-bearing builder keeps its `Error` and other
non-opening control fields with `CloseCall`. If that builder's batch needs several slices, the selector attaches
`CloseCall` to the final slice; a close without a batch waits behind all earlier slices. Opening and schema fields
from the same builder accompany its first slice or precede it. Consequently, one accepted composite builder may
produce multiple frames and the peer may observe its fields in separate views. Each frame still carries at most one
batch metadata object, and a schema always precedes or accompanies its first batch slice.

`SendReadyCallQueue` is a FIFO of call IDs with a membership flag per call, so each call appears at most once. Admission
of a new control or batch and receipt of peer credit mark a call for a selection attempt. After selecting one frame,
the selector moves that call to the tail if it still has eligible work. It calls
`RecordBatchSendQueueInterface::dequeue_slice(max_frame_buffer_bytes)` only when the call gets a turn; an empty result
with `empty() == false` means its front batch is blocked. The selector removes that call from the ready FIFO until
new work or credit marks it again. A control arriving while the batch is blocked makes the call ready for that
control. This uses the send queue's existing selection operation without adding a second readiness API. The maximum
buffer target and one-row oversubscription belong to the send queue; the encoder enforces the frame's serialized
FlatBuffers limit.

Each ready call gets at most one complete frame per visit, then moves behind other ready calls. Stream 0 remains
first whenever it has an eligible message; sustained stream-0 traffic can delay calls. Neither the ready FIFO nor
the selector counts partial socket writes as new turns: `ActiveTransmission` finishes one frame before the loop
selects another.

For example, call 7 sends its first batch A without credit. Its later batch B waits for credit, but a subsequently
accepted `Reset` R on call 7 is selected while B waits. Once peer credit makes B sendable, the selector returns B's
first slice. If call 9 is also ready, the selected frames alternate between calls 7 and 9 while both remain ready.
If stream 0 has `KeepAlive` K pending, K is selected before either call's next frame. A queued `CloseConnection` C
instead waits until their accepted call work has finished.

The numbered [selector data flow](event_loop_selector.mmd) shows one batch-send path. A verified credit grant (steps
5–9) occurs only when one arrives; a blocked slice at step 14 ends that selection attempt. The loop starts another
selection only after the active transmission completes.

![Outbound selector data flow](event_loop_selector.svg)

The [selector call sequence](event_loop_selector_call_order.mmd) shows the same handoffs over time. It follows a
ready call with a batch; the credit exchange occurs only when a verified grant arrives, and the selector checks
stream 0 before consulting `SendReadyCallQueue`.

![EventLoop and outbound selector call order](event_loop_selector_call_order.svg)

The following sketch names the internal operations and ownership. `ControlPart` and `Status` stand for the concrete
builder-fragment and error types chosen during implementation; `RecordBatchSlice` follows the revised wrapper-based
contract assumed for PR #130. `PendingBatchMarker` stores only ordering and row-progress metadata.

```cpp
enum class ControlPlacement { Independent, BeforeFirstSlice, WithFinalSlice, AfterPriorBatches };

struct PendingControl {
    ControlPart fields;
    std::uint64_t admission_order;
    std::optional<std::uint64_t> batch_order;
    ControlPlacement placement;
};

struct PendingBatchMarker {
    std::uint64_t admission_order;
    std::int64_t rows_remaining;
    bool first_slice_pending = true;
};

struct SelectedOutbound {
    std::uint64_t stream_id;
    std::optional<ControlPart> control;
    std::optional<RecordBatchSlice> batch;
};

class OutboundMessageSelector {
public:
    Status admit(OutboundMessage&& message);
    std::uint32_t add_peer_credit(std::uint64_t stream_id, std::uint32_t bytes);
    std::optional<SelectedOutbound> next(std::uint64_t max_frame_buffer_bytes);
    void retire_call(std::uint64_t stream_id);

private:
    struct CallOutboundState {
        std::unique_ptr<RecordBatchSendQueueInterface> send_queue;
        std::deque<PendingControl> pending_controls;
        std::deque<PendingBatchMarker> pending_batches;
        // Outbound schema and close state.
    };
    std::deque<std::unique_ptr<interface::ControlMessageBuilder>> stream_zero_controls_;
    SendReadyCallQueue ready_calls_; // call IDs and membership bookkeeping only
    // CallOutboundState map keyed by stream ID.
};
```

### Close, failure, and ownership

`CloseConnection` is the last accepted connection message. It becomes eligible only after all previously accepted
call work, including credit-blocked slices and call closes, has been selected and fully transmitted. While that
barrier is waiting, the selector continues to serve ready calls despite stream-0 priority. If the absolute shutdown
deadline expires first, the loop stops transport work and releases the selector's pending messages; it does not send
`CloseConnection` ahead of them. Once the close frame completes, the loop sends no ordinary traffic.

A verified peer `CloseCall` makes that call's outbound state terminal: the selector removes its ready entry, drops
unsent controls and batches, and ignores later credit for that retired call. A selected frame already owned by
`ActiveTransmission` retains its buffers until its write completes or the loop aborts. Admission, conversion,
slicing, or encoding failure latches the loop's first terminal error and releases all unselected and active owners
after socket work stops. A selected message is not retried after an encoder failure because the connection is
terminal; successful encoding transfers its buffer owners to `ActiveTransmission`.

## A dispatch turn

Descriptor tokens distinguish the socket, outbound notification, and shutdown notification. Registrations use
level-triggered readiness. Tokens remain stable for the loop's lifetime; the scheduler removes registrations before
releasing their descriptors. The loop retains the socket object until this removal, even after transport shutdown.

A dispatch turn performs the following bounded phases:

1. Consume the synchronized shutdown request and check expired deadlines. Record a fatal socket error before starting
   ordinary work. A hangup flag alone still permits reading the remaining bytes to establish EOF or complete a close.
2. Continue `IncrementalReceiver`. When a frame is complete, use `WireMessageDecoder` to verify it and plan inline
   buffers; when those buffers are complete, use the decoder to construct and publish the inbound message. Apply its
   verified credit to the appropriate send queue before publishing the corresponding Context-facing allowance.
3. Drain outbound notifications, then admit queued logical messages into `OutboundMessageSelector`.
4. Continue `ActiveTransmission`; when it finishes, ask the selector for the next message, encode it, and begin its
   transmission.
5. Recheck terminal state, queued work, pending writes, and deadlines, then expose the next descriptor interests.
