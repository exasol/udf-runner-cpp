# EventLoop Design Overview

## Context and goals

### Scope
This design addresses [#160](https://github.com/exasol/udf-runner-cpp/issues/160) and specifies the
runner beneath the [background-thread contract](../background_thread_design.md) : the scheduler owns
readiness waits, and `EventLoop` owns transport progress for one connection.

### Dependency baseline
The integration baseline is [PR #130](https://github.com/exasol/udf-runner-cpp/pull/130) at
`ecdd6e0` , including review comments through November 30, 2026, and
[PR #147](https://github.com/exasol/udf-runner-cpp/pull/147) at `5b487d7` ; the existing
implementation and those dependency changes do not yet provide every interface shown here.

### Record-batch input
Context sends unsliced record batches with the total serialized buffer size and consumed admission
budget, while `RecordBatchSendQueue` computes row sizes when selecting slices, as agreed in the
[row-sizing review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740417035) and
[unsliced-input review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740648156) .

### Batch wrapper ownership
Batch ownership crosses the queue through `ArrowArrayWrapper` and then through `RecordBatchWrapper`
; both retain `MessageBufferReleaser` for their owned buffers, as agreed in the
[wrapper review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740365757) and PR
#147 review, while conversions remain free functions in the Arrow bridge and the core API exposes no
Arrow C++ symbols.

## Constraints and strategy

### Wire behavior authority
The [low-level protocol](../../protocol/low_level/protocol.md) and
[data-stream rules](../../protocol/low_level/data_stream.md) define frame-size limits, first-batch
credit exceptions, schema order, and close semantics; this design specifies runner scheduling and
lifetime policy within those rules.

### Scheduler and transport roles
The scheduler runs one active executor for an event loop, including under a future thread-pool
scheduler, while Context-facing operations run concurrently on the single Context thread.

## Structure

### Transport boundaries
`EventLoop` delegates outbound transmission and inbound message reception to its direct components;
the linked component specs own their internal contracts, and the selector and incremental receiver
specs describe those components' child classes.

| Component | Responsibility | Design |
| --- | --- | --- |
| `OutboundMessageSender` | Admits outbound messages and writes selected messages until the socket blocks | [Write path](event_loop_write_path_design.md#class-outboundmessagesender) |
| `OutboundMessageSelector` | Schedules stream-0 controls and per-call messages | [Selector](event_loop_outbound_selector_design.md#class-outboundmessageselector) |
| `InboundMessageReceiver` | Retains a message reader across socket backpressure | [Read path](event_loop_read_path_design.md#class-inboundmessagereceiver) |
| `IncrementalReceiver` | Coordinates frame and inline-buffer reading for one message | [Incremental receiver](event_loop_incremental_receiver_design.md#class-incrementalreceiver) |
| `InboundQueue` | Carries inbound messages and terminal results to Context | [Inbound queue](../inbound_queue_design.md#class-inboundqueue) |
| `WaitableBlockingQueue` | Provides wait-then-drain storage for inbound entries | [Queue wrapper](../waitable_blocking_queue_design.md#class-waitableblockingqueue) |

### EventLoop system structure
The diagram shows the scheduler and Context boundaries, EventLoop-owned transport components, and
the allocator-pool reference borrowed by the inbound receiver.

![EventLoop ownership structure](diagrams/event_loop_design_structure.svg)

[Mermaid source](diagrams/event_loop_design_structure.mmd)

### Class: EventLoop

#### Context and goals

##### Connection coordinator
`EventLoop` coordinates socket progress for one connection and implements the Context-facing
`BackgroundThreadInterface` operations together with the scheduler-facing `EventLoopInterface`
readiness contract.

#### Constraints and strategy

##### Socket and queue boundary
`EventLoop` owns the connected nonblocking socket, outbound and inbound queue handles, sender, and
receiver; it retains the socket until the scheduler removes its readiness registration, and receives
shutdown through the outbound queue as `CloseConnection` .

#### Structure

##### Direct ownership relationships
The class owns the socket, queues, sender, receiver, first terminal error, peer-close state, and
scheduler-thread-only inbound schema, deadline, and close-exchange state; the receiver borrows the
Context-owned allocator pool.

```mermaid
classDiagram
    class EventLoop
    class Socket
    class OutboundQueue
    class InboundQueue
    class OutboundMessageSender
    class InboundMessageReceiver
    class AllocatorPool
    EventLoop *-- Socket
    EventLoop *-- OutboundQueue
    EventLoop *-- InboundQueue
    EventLoop *-- OutboundMessageSender
    EventLoop *-- InboundMessageReceiver
    InboundMessageReceiver ..> AllocatorPool : borrowed
```

#### Interfaces

##### EventLoop C++ contract
The public operations delegate inbound waiting and draining to `InboundQueue` , while readiness
operations expose the scheduler contract and the constructor transfers ownership of the socket and
transport components.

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
    socket::Socket socket_;
    WaitableQueue<SpscQueue<OutboundMessage>> outbound_queue_;
    InboundQueue inbound_queue_;
    InboundMessageReceiver inbound_receiver_;
    OutboundMessageSender outbound_sender_;
    std::optional<ErrorInfo> first_terminal_error_; // Scheduler thread only.
    bool peer_close_received_{}; // Scheduler thread only.
    // Scheduler-thread-only inbound schema, deadline, and close-exchange state.
};
```

##### Inbound queue delegation
`wait_until()` and `dequeue_inbound_messages()` use the
[InboundQueue wait and drain contract](../inbound_queue_design.md#wait-result-classification) ,
which owns inbound-entry classification and the Context-thread-only terminal-result latch.

#### Behavior

##### Readiness descriptor snapshot
The socket remains registered for reads and terminal events, writable interest is present only while
an encoded transmission has bytes remaining, and the outbound notification descriptor uses a stable
token for the loop lifetime.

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

##### Readiness dispatch order
Dispatch handles fatal socket errors first, reads and publishes complete inbound messages before
admitting outbound work, then writes until the socket blocks or no message is selectable; continuous
readable input can delay outbound work.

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

##### Dispatch finalization
Finalization publishes the first terminal error, stops after the close exchange completes, and
rechecks transport deadlines and outbound work.

```cpp
void EventLoop::finish_dispatch() {
    if (has_terminal_error()) publish_first_terminal_result_and_stop_ordinary_io();
    if (peer_close_received_ && close_exchange_is_complete()) stop_connection_io();
    recheck_transport_deadlines_and_outbound_work();
}
```

##### Next transport deadline
The scheduler bounds its next readiness wait by the earliest active transport deadline;
`CloseConnection` does not add a separate shutdown deadline.

```cpp
std::optional<Clock::time_point> EventLoop::get_next_deadline() const {
    return transport_deadlines_.next();
}
```

#### Cross-cutting concepts and decisions

##### Thread access
Neither thread reads the other thread's mutable transport or dispatch state: the scheduler accesses
the socket, receiver, sender, and transport state, while Context owns its terminal-result latch and
the allocator pool remains alive until loop execution ends.

| State | Owner and access |
| --- | --- |
| Connected nonblocking `socket::Socket` | Loop; scheduler thread only |
| `InboundMessageReceiver` | Loop; scheduler thread only |
| `OutboundMessageSender` | Loop; scheduler thread only |
| Outbound waitable SPSC queue | Context produces; scheduler consumes |
| `InboundQueue` | Loop owns it; scheduler publishes; Context waits and drains; terminal-result latch is Context-thread-only |
| Allocator pool | Context owns it and keeps it alive until loop execution has ended |

##### Context facade
`BackgroundThreadImpl` forwards Context-facing calls through the same `InboundQueue` contract used
by direct thread-pool access to `EventLoop` ; the
[WaitableBlockingQueue interface](../waitable_blocking_queue_design.md#wait-dequeue-and-drain-contract)
specifies the underlying staged-entry behavior.

##### Stream transport state
The sender owns per-call outbound transport state, and EventLoop owns inbound schema state; Context
retains the authoritative worker-facing registry in [stream management](../stream_management.md) ,
while locally accepted or validated peer openings create transport state and close retires it
without late frames recreating state or replenishing credit.

#### Quality and risks

##### Terminal error and close handling
EventLoop stores and publishes the first terminal transport error, stops ordinary I/O, and retains
the socket until readiness registrations are removed; after its close frame completes, it sends no
ordinary traffic while waiting for the peer close message.

## Interfaces

### Background-thread boundary
The [BackgroundThread design](../background_thread_design.md) owns the Context-facing queue aliases
and interface definitions; the `EventLoop` class subsection above is authoritative for the EventLoop
contract.

## Behavior

### Component dispatch contract
The [EventLoop readiness dispatch order](#readiness-dispatch-order) is authoritative for
system-level ordering; inbound processing and outbound admission details are specified by the
[read path](event_loop_read_path_design.md#read-until-block-or-terminal-result) and
[write path](event_loop_write_path_design.md#admission-before-transmission) .

## Cross-cutting concepts and decisions

### Component decision ownership
System-wide scheduling and thread-access decisions belong to this overview; component-specific
admission, reader, and transmission contracts remain authoritative in their owning specs linked from
[Transport boundaries](#transport-boundaries) .

## Quality and risks

### Readiness and transport boundary
The loop keeps registrations stable through shutdown and does not recreate retired call state from
late frames; protocol framing and close rules remain defined by the linked protocol documents.
