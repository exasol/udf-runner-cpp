# EventLoop Design Overview

## Context and goals

### Scope and dependency assumptions

This design addresses [#160](https://github.com/exasol/udf-runner-cpp/issues/160). It describes the intended
implementation beneath the [background-thread contract](../background_thread_design.md). The scheduler owns readiness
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

The [low-level protocol](../../protocol/low_level/protocol.md) and
[data-stream rules](../../protocol/low_level/data_stream.md) remain authoritative for wire behavior. Frame-size limits,
first-batch credit exceptions, schema order, and close semantics come from those documents. Scheduling and lifetime
choices below are runner implementation policy.


## Constraints and strategy

### Governing constraints
The scheduler owns readiness waits, and EventLoop owns nonblocking transport progress. Protocol and data-stream
documents define wire rules; this overview defines thread ownership and dispatch policy.

## Structure

### Transport components

`EventLoop` coordinates the components it calls directly. `InboundMessageReceiver` provides the inbound message
boundary, and `OutboundMessageSender` hides outbound selection, encoding, and transmission:

| Component | Responsibility | Owns |
| --- | --- | --- |
| `OutboundMessageSender` | Admits outbound messages, maintains call lifecycle and peer credit, and writes selected messages until the socket blocks | Outbound selection and transmission progress |
| `InboundMessageReceiver` | Creates and retires one reader per message, preserving it while the socket would block | Per-message reader lifecycle state |

### EventLoop ownership structure
The diagram shows the scheduler and Context boundaries, EventLoop-owned transport components, and the allocator-pool
reference borrowed by the inbound receiver.

![EventLoop ownership structure](diagrams/event_loop_design_structure.svg)

[Mermaid source](diagrams/event_loop_design_structure.mmd)

See the [write path design](event_loop_write_path_design.md#outboundmessagesender),
[outbound selector design](event_loop_outbound_selector_design.md#choosing-the-next-call),
[read path design](event_loop_read_path_design.md#inboundmessagereceiver), and
[IncrementalReceiver design](event_loop_incremental_receiver_design.md#reader-components) for path-specific component
behavior and pseudocode. The matching Mermaid sources and SVGs remain alongside those documents.

## Interfaces

### EventLoop class sketch

`EventLoop` implements the Context-facing `BackgroundThreadInterface` operations and the scheduler-facing
`EventLoopInterface` readiness contract. The constructor takes ownership of the socket, queues, sender, and receiver;
the receiver retains its non-owning reference to the Context-owned allocator pool. The queue aliases and interface
definitions are in the [BackgroundThread design](../background_thread_design.md); the queue wrapper contract is in the
[WaitableBlockingQueue design](../waitable_blocking_queue_design.md#interface).

The sketch shows the directly owned components and thread-specific state. The concrete representations of inbound
schema, deadline, and close-exchange state remain internal to the implementation; dispatch behavior is shown below and
in the path-specific designs.

```cpp
class EventLoop final : public EventLoopInterface {
public:
    EventLoop(socket::Socket socket,
              WaitableQueue<SpscQueue<OutboundMessage>> outbound_queue,
              InboundQueue inbound_queue,
              OutboundMessageSender outbound_sender,
              InboundMessageReceiver inbound_receiver);

    BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline) override;
    bool enqueue_outbound_messages(OutboundBatch& messages) override;
    bool enqueue_outbound_message(OutboundMessage& message) override;
    InboundBatch dequeue_inbound_messages() override;
    void request_shutdown(std::chrono::steady_clock::time_point deadline) noexcept override;

    std::vector<WaitableDescriptor> descriptor_snapshot() const override;
    void dispatch_ready_events(std::span<const EpollReadyEvent> events) override;
    std::optional<std::chrono::steady_clock::time_point> get_next_deadline() const override;

private:
    void receive_inbound_until_block_or_terminal();
    void process_inbound_message(InboundMessage message);
    void admit_outbound_messages(bool notification_ready);
    void write_outbound_until_would_block(bool socket_writable);
    void finish_dispatch();

    socket::Socket socket_;
    WaitableQueue<SpscQueue<OutboundMessage>> outbound_queue_;
    InboundQueue inbound_queue_;
    InboundMessageReceiver inbound_receiver_;
    OutboundMessageSender outbound_sender_;

    std::optional<ErrorInfo> first_terminal_error_; // Scheduler thread only.
    bool peer_close_received_{}; // Scheduler thread only.
    // Scheduler-thread-only inbound schema, transport-deadline, and close-exchange state.
};
```

`wait_until()` and `dequeue_inbound_messages()` delegate to `inbound_queue_`. The queue owns inbound entry
classification and the Context-thread-only terminal-result latch, separate from EventLoop's scheduler-owned transport
state. See the [InboundQueue design](../inbound_queue_design.md).

## Behavior

### EventLoop readiness methods

Descriptor tokens distinguish the socket and outbound notification. Registrations use level-triggered readiness.
Tokens remain stable for the loop's lifetime; the scheduler removes registrations before releasing their descriptors.
The loop retains the socket object until this removal, even after transport shutdown. Connection shutdown enters
through the outbound queue as `CloseConnection`; there is no separate shutdown request or notification descriptor.

#### `descriptor_snapshot()`

The socket stays registered for reads and terminal events. Writable interest is present only while an encoded
transmission has bytes remaining. The outbound queue notification descriptor uses a stable token for the loop's
lifetime.

```cpp
std::vector<WaitableDescriptor> EventLoop::descriptor_snapshot() const {
    auto socket_interest = EpollInterest::Readable | EpollInterest::Error | EpollInterest::Hangup;
    if (outbound_sender_.has_pending_write()) {
        socket_interest |= EpollInterest::Writable;
    }

    return {
        {socket_.file_descriptor(), socket_interest, SocketToken},
        {outbound_queue_.notification_fd(), EpollInterest::Readable, OutboundToken},
    };
}
```

#### `dispatch_ready_events(events)`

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

#### `get_next_deadline()`

The scheduler uses this absolute steady-clock deadline to bound its next readiness wait. The loop returns the earliest
active transport deadline, or no deadline when none exists. A `CloseConnection` message initiates shutdown through the
outbound queue; it does not add a separate shutdown deadline.

```cpp
std::optional<Clock::time_point> EventLoop::get_next_deadline() const {
    return transport_deadlines_.next();
}
```

## Cross-cutting concepts and decisions

### State and thread access

An event loop serves one connection. Its scheduler-side state has one active executor at a time, including under a
future thread-pool scheduler. Context-facing operations run concurrently on the single Context thread. Neither side
reads the other's mutable transport or dispatch state directly.

| State | Owner and access |
| --- | --- |
| Connected nonblocking `socket::Socket` | Loop; scheduler thread only |
| `InboundMessageReceiver` | Loop; scheduler thread only |
| `OutboundMessageSender` | Loop; scheduler thread only |
| Outbound waitable SPSC queue | Context produces; scheduler consumes |
| `InboundQueue` | Loop owns it; scheduler publishes; Context waits and drains; its terminal-result latch is Context-thread-only |
| Allocator pool | Context owns it and keeps it alive until loop execution has ended |

`BackgroundThreadImpl` forwards Context-facing calls through the same `InboundQueue` contract used when a thread-pool
scheduler accesses `EventLoop` directly. Queue implementation details are specified in the
[WaitableBlockingQueue design](../waitable_blocking_queue_design.md#interface), separate from EventLoop's dispatch state.

Per-call outbound transport state is owned by the sender; its implementation and per-call queue are described in the
[outbound selector design](event_loop_outbound_selector_design.md#calloutboundstate). EventLoop holds no worker `Call`
object and accesses outbound state only through `OutboundMessageSender`. It also owns inbound schema state.
Context retains the authoritative worker-facing registry and stream validation described in
[stream management](../stream_management.md). Transport state
is created for a locally accepted opening message or a validated peer opening message and is retired on close. Late
frames are still fully consumed to preserve framing, but do not recreate retired transport state or replenish its
credit.

## Quality and risks

### Failure and shutdown boundary
The first terminal transport error is published once, and ordinary I/O stops. The socket remains alive until the
scheduler removes its readiness registration. The close exchange also stops ordinary traffic after its close frame
completes.
