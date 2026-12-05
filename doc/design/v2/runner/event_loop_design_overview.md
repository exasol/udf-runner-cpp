# EventLoop Design Overview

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

`EventLoop` coordinates its scheduler-side components. `InboundMessageReceiver` composes incremental socket receive
and decoding; the outbound encoder converts selected messages without doing socket I/O:

| Component | Responsibility | Owns |
| --- | --- | --- |
| `OutboundMessageSelector` | Prioritizes stream 0, then chooses a ready call and delegates its message choice through `CallOutboundStateInterface` | Stream-0 control FIFO, `SendReadyCallQueue`, and per-call interface objects |
| `CallOutboundState` | Chooses the next control message or batch slice for one call | Outbound schema, pending controls, and one `RecordBatchSendQueueInterface` |
| `WireMessageEncoder` | Encodes a selected `ControlMessage`, `CallMessage`, or `RecordBatchSlice` into one complete wire transmission | Temporary conversion state; transfers encoded storage and buffer owners to `ActiveTransmission` |
| `ActiveTransmission` | Continues a partially written wire transmission | Length prefix, serialized frame, inline-buffer owners, segment index, and byte offset |
| `InboundMessageReceiver` | Creates and retires one reader per message, preserving it while the socket would block | Allocator pool reference, `WireMessageDecoder`, factory, and active reader |
| `IncrementalReceiver` | Orchestrates frame-reader and inline-buffer-reader progress for one message ([details](event_loop_incremental_receiver_design.md)) | Stage, helper factory, and active readers |
| `IncrementalBufferReadersFactory` | Creates a frame reader at message start and an inline-buffer reader when its decoded plan is known | Per-message allocator lease and borrowed decoder reference |
| `IncrementalFrameReader` | Incrementally reads and validates the length prefix, allocates and reads one frame body, then decodes it into an inline-buffer plan | Message allocator lease, decoder reference, prefix and frame progress, and allocator-backed frame storage |
| `IncrementalInlineBufferReader` | Allocates and incrementally reads planned inline buffers, then constructs the typed inbound message | Message allocator lease, decoder reference, decoded frame plan, partial Arrow buffers, and buffer-read progress |
| `WireMessageDecoder` | Verifies frame metadata, plans inline buffers, and creates typed inbound messages | No socket state; called by the frame and inline-buffer readers |

See the [write path design](event_loop_write_path_design.md), [read path design](event_loop_read_path_design.md), and
[IncrementalReceiver design](event_loop_incremental_receiver_design.md) for path-specific component behavior and
pseudocode. The matching Mermaid sources and SVGs remain alongside those documents.

## State and thread access

An event loop serves one connection. Its scheduler-side state has one active executor at a time, including under a
future thread-pool scheduler. Context-facing operations run concurrently on the single Context thread. Neither side
reads the other's mutable transport or dispatch state directly.

| State | Owner and access |
| --- | --- |
| Connected nonblocking `socket::Socket` | Loop; scheduler thread only |
| `InboundMessageReceiver`, `IncrementalReceiver`, the helper factory and both incremental read helpers, and `WireMessageDecoder` | Loop; scheduler thread only |
| `OutboundMessageSelector` and its `CallOutboundState` instances | Loop; scheduler thread only |
| `WireMessageEncoder` and `ActiveTransmission` | Loop; scheduler thread only |
| Outbound waitable SPSC queue | Context produces; scheduler consumes |
| Inbound blocking SPSC queue | Scheduler produces; Context consumes |
| Staged inbound message and observed terminal result | Loop's Context-facing endpoint; Context thread only |
| Allocator pool | Context owns it and keeps it alive until loop execution has ended |

`BackgroundThreadImpl` forwards Context-facing calls; staging belongs to the loop's Context-facing endpoint so direct
pool scheduling has identical behavior. It is not shared with the scheduler-side `InboundMessageReceiver`.

Per-call transport state consists of selector-owned `CallOutboundState` and loop-owned inbound schema state. It holds
no worker `Call` object. `EventLoop` accesses outbound state only through `OutboundMessageSelector`.
Context retains the authoritative worker-facing registry and stream validation described in
[stream management](stream_management.md). Transport state
is created for a locally accepted opening message or a validated peer opening message and is retired on close. Late
frames are still fully consumed to preserve framing, but do not recreate retired transport state or replenish its
credit.

## EventLoop readiness methods

Descriptor tokens distinguish the socket and outbound notification. Registrations use level-triggered readiness.
Tokens remain stable for the loop's lifetime; the scheduler removes registrations before releasing their descriptors.
The loop retains the socket object until this removal, even after transport shutdown. Connection shutdown enters
through the outbound queue as `CloseConnection`; there is no separate shutdown request or notification descriptor.

### `descriptor_snapshot()`

The socket stays registered for reads and terminal events. Writable interest is present only while an encoded
transmission has bytes remaining. The outbound queue notification descriptor uses a stable token for the loop's
lifetime.

```cpp
std::vector<WaitableDescriptor> EventLoop::descriptor_snapshot() const {
    auto socket_interest = EpollInterest::Readable | EpollInterest::Error | EpollInterest::Hangup;
    if (active_transmission_.has_pending_bytes()) {
        socket_interest |= EpollInterest::Writable;
    }

    return {
        {socket_.file_descriptor(), socket_interest, SocketToken},
        {outbound_queue_.notification_fd(), EpollInterest::Readable, OutboundToken},
    };
}
```

### `dispatch_ready_events(events)`

The event loop handles terminal socket errors before ordinary work. When read and outbound readiness arrive together, it
publishes complete inbound messages before admitting outbound messages. It reads until `InboundMessageReceiver`
returns `WouldBlock`; continuous readable input can delay outbound work. It writes until the socket would block or
outbound work is exhausted. The helpers below are private implementation details; they do not change the three public
readiness methods.

```cpp
void EventLoop::dispatch_ready_events(std::span<const EpollReadyEvent> events) {
    const auto ready = classify_by_stable_token(events);

    if (ready.socket_error && socket_.has_fatal_error()) {
        store_first_error(socket_.error_info());
    }

    if (!has_terminal_error() && (ready.socket_readable || ready.socket_hangup)) {
        receive_inbound_until_block_or_terminal();
    }

    admit_outbound_messages(ready.outbound_notification);
    write_outbound_until_would_block(ready.socket_writable);
    finish_dispatch();
}
```

The dispatch helpers preserve this order: process inbound messages first, admit outbound queue work next, then write
until the socket would block or no message is selectable. The read and write documents define those helpers in detail.

Dispatch finalization publishes terminal errors, stops after the close exchange completes, and rechecks deadlines and
outbound work:

```cpp
void EventLoop::finish_dispatch() {
    if (has_terminal_error()) publish_first_terminal_result_and_stop_ordinary_io();
    if (peer_close_received_ && close_exchange_is_complete()) stop_connection_io();
    recheck_transport_deadlines_and_outbound_work();
}
```

### `get_next_deadline()`

The scheduler uses this absolute steady-clock deadline to bound its next readiness wait. The loop returns the earliest
active transport deadline, or no deadline when none exists. A `CloseConnection` message initiates shutdown through the
outbound queue; it does not add a separate shutdown deadline.

```cpp
std::optional<Clock::time_point> EventLoop::get_next_deadline() const {
    return transport_deadlines_.next();
}
```
