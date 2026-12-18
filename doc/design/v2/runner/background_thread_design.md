# Background Thread Design

## Purpose and boundary

The `BackgroundThreadInterface` connects a worker-facing `Context` to socket I/O. The production implementation,
`BackgroundThreadImpl`, owns an `EventLoop` and the `Thread` that executes it. `ContextManager` creates the implementation
and starts its thread after the socket, queues, and event-loop state are ready. `ContextImpl` receives only the
interface and does not perform socket I/O.

The event loop contains transport processing and exposes the descriptors and readiness interests needed by a
scheduler. The first scheduler is a dedicated thread with a Linux epoll wait. A future pool scheduler can wait on the
same event-loop descriptors and dispatch readiness without changing framing, queue, or socket processing rules.
Scheduler code owns blocking readiness waits; `EventLoop` owns readiness handling and transport state.

The Context-facing message and close semantics remain defined by
[context_implementation.md](context_implementation.md). Wire framing and protocol rules remain defined by the
[low-level protocol](../protocol/low_level/protocol.md).

## Components and ownership

![Background-thread ownership and use relationships](background_thread_ownership.svg)

The [Mermaid source](background_thread_ownership.mmd) is the source of truth for this component diagram.

`EventLoop` owns both queue objects for their full lifetime. It also implements the operations of
`BackgroundThreadInterface`; `ContextImpl` accesses the queues only through that interface and holds no queue
references. The event loop is the outbound consumer and inbound producer, while Context is the opposite endpoint of
each queue. The two queues are the cross-thread boundary. The outbound queue is a
`WaitableQueue<SpscQueue<OutboundQueueEntry>>`, where each entry holds either one complete message or a complete
batch. A batch occupies one queue entry, so enqueue either accepts the whole batch or leaves it with Context; the
event loop flattens accepted batches while draining and preserves their FIFO order relative to single messages. Its
eventfd lets the event loop wait for either outbound work or socket readiness. The inbound queue is Moodycamel's
unbounded `BlockingReaderWriterQueue<InboundQueueEntry>`. It has dynamically growing storage and adds blocking and
timed blocking dequeue operations to the non-circular SPSC queue API. The repository's `SpscQueue` alias names the
nonblocking `ReaderWriterQueue`; the inbound queue uses the blocking counterpart from the same upstream library.
The outbound and inbound queue boundaries are separate components: outbound enqueue is non-blocking and waitable by
the scheduler, while inbound dequeue may block the Context. `EventLoop` composes both and owns their queue storage.
See the [Moodycamel queue documentation](https://github.com/cameron314/readerwriterqueue#use).

`EventLoop` directly uses each `Context`'s allocator pool for inbound message storage. The pool contract, allocator
interfaces, and message-buffer release ownership are defined in the [allocator pool design](allocator_pool_design.md).

`EventLoop` owns the connected non-blocking socket, frame decoder, receive buffer, pending partial writes, protocol
connection state, transport deadlines, and both queue instances. It never calls worker code or blocks while publishing
inbound messages. The unbounded inbound queue grows as needed; its consumer blocks only when it is empty.

`BackgroundThreadImpl` owns an `EventLoop` and a `Thread` created by `ThreadFactory`. Its task runs the dedicated
scheduler, which waits on the event loop's descriptors with `LinuxEpoll`, passes readiness events to the loop, and
reconfigures interest as requested by the loop. The wrapper delegates Context-facing operations to its `EventLoop`.
The scheduler accesses the loop directly; it does not reach it through the Context-facing interface.

In a thread-pool configuration, the scheduler holds and schedules the `EventLoop` directly. It does not require a
dedicated-thread wrapper around the loop. The loop's descriptor and readiness contract is the scheduling boundary for
both configurations.

## Event-loop descriptor contract

The event loop exposes a snapshot of descriptors and readiness interests. The initial set includes:

- the connected socket, always watched for readable, error, and hangup events;
- the outbound queue notification fd, watched for readability.

The socket is watched for writable readiness only while encoded bytes remain pending. An always-writable socket would
cause a busy loop. After handling readiness or queue work, the loop returns the updated interests to the scheduler.
The scheduler does not interpret queue notifications as message counts and does not own socket or queue state.

Before the scheduler blocks, the loop drains currently available outbound items and checks the queue again after
updating interests. This closes the enqueue-versus-wait race: if an enqueue happens before the check, the loop sees the
item; if it happens after the check, the waitable queue's eventfd wakes the scheduler. The loop drains notifications,
then drains the queue until empty. `EAGAIN` while draining eventfd means there are no more notification counts to read;
it is not a queue error.

The scheduler refreshes its epoll registrations from the loop's latest descriptor snapshot before waiting. Each
registration carries the descriptor's token; readiness events return those tokens to the loop for dispatch. The
scheduler computes its wait timeout from the loop's next deadline, then dispatches returned readiness events or a
timer wakeup to the loop. A timer wakeup has no readiness events and lets the loop process expired transport
deadlines. The scheduler owns waiting and registration refresh, while the loop owns socket and queue behavior.

The loop handles socket readiness using non-blocking operations. It treats `EINTR` as retryable and `EAGAIN` or
`EWOULDBLOCK` as a return to readiness waiting. It reads arbitrary fragments into the decoder, publishes complete
verified messages in order, and retains incomplete bytes. It serializes outbound logical messages into frames and
preserves FIFO order across partial writes. Read and write processing are bounded per cycle so continuous activity in
one direction does not starve the other. Detailed send credit and stream ordering rules are in
[context implementation](context_implementation.md#background-credit-and-split-state).

When socket and outbound readiness arrive together, the loop records terminal socket errors first, processes readable
socket bytes and publishes complete inbound messages, then processes outbound messages and pending writes. It rechecks
terminal state, the outbound queue, and pending writes before sleeping again. A malformed frame and a terminal
transport error latch the first `ErrorInfo`, stop ordinary I/O, and notify inbound waiters.

## Dedicated-thread lifecycle

Construction does not start execution. `BackgroundThreadImpl` creates its `Thread` through `ThreadFactory` with a task
that runs the dedicated scheduler. `ContextManager` starts that thread only after the event loop and queue endpoints are
fully initialized. A thread-start failure is reported to ContextManager, which does not publish a usable context.

The lifecycle is:

```text
Constructed -> Started -> Running -> StopRequested -> Joined
                    \          \-> Failed -> Joined
                     \-> startup failure
```

The first terminal loop failure is latched and published as an internal `BackgroundThreadResult` entry in the inbound
queue. A Context waiting for work wakes through the same blocking SPSC dequeue used for inbound messages. The queue
entry distinguishes a terminal result from a protocol message, so no synthetic protocol view reaches the dispatcher.

The Context owns protocol shutdown policy. It stops accepting new worker messages, queues the required
`CloseConnection` message, and calls `request_shutdown(deadline)` with its absolute steady-clock deadline. The event
loop sends accepted messages in FIFO order, completes the close exchange when possible, and exits when the peer reply
arrives or the deadline expires. On deadline expiry it stops socket work and releases messages still owned by the
transport. `BackgroundThreadImpl` joins its thread before releasing the event loop, socket, or queue endpoints. A
terminal socket or protocol failure skips the close exchange and preserves the first failure.

The deadline is absolute so nested waits do not reset the shutdown budget. The thread remains joinable until its task
has returned; timed-out shutdown waiting never detaches or destroys a running task. This follows the
[ThreadFactory join contract](thread_factory_design.md#join-contract).

## Context-facing interface

The inbound queue carries either a verified message or a background event:

```cpp
using InboundQueueEntry = std::variant<InboundMessage, BackgroundThreadResult>;
using InboundQueue = third_party::moodycamel::BlockingReaderWriterQueue<InboundQueueEntry>;
```

`wait_until()` waits on this queue, using a timed blocking dequeue when the caller supplies a deadline. If it removes an
inbound message, it stages that message inside `BackgroundThreadImpl` and returns `InboundAvailable`; the next
`dequeue_inbound_messages()` includes the staged message before draining the remaining available entries. A terminal
entry is latched and returned as `ShutdownRequested`. `dequeue_inbound_messages()` also recognizes and latches a
terminal entry if it encounters one while draining, and never exposes that entry as a protocol message. This preserves
the existing wait-then-drain interface without an inbound notification fd. The non-circular queue grows as needed;
only its consumer blocks when it is empty.

The conceptual Context-facing interface is:

```cpp
class BackgroundThreadInterface {
public:
    virtual BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline) = 0;
    virtual bool enqueue_outbound_messages(OutboundBatch& messages) = 0;
    virtual bool enqueue_outbound_message(OutboundMessage& message) = 0;
    virtual InboundBatch dequeue_inbound_messages() = 0;
    virtual void request_shutdown(
        std::chrono::steady_clock::time_point deadline) noexcept = 0;
};

class BackgroundThreadImpl final : public BackgroundThreadInterface {
    std::unique_ptr<EventLoopInterface> event_loop;
    std::unique_ptr<Thread> thread;
};
```

At the EventLoop boundary, `OutboundMessageQueueInterface` exposes this queue through `enqueue_outbound_message()`,
`enqueue_outbound_messages()`, and `try_dequeue_outbound_message()`, plus its eventfd descriptor and notification
drain operation. Enqueue returns false without changing the caller's message or batch when storage rejects it. A
successful batch enqueue preserves the batch as one queue entry; the EventLoop reads its messages one by one in order.
Notification counts describe eventfd writes, not the number of messages, so the consumer drains the queue until empty.

`EventLoopInterface` extends `BackgroundThreadInterface` and owns the descriptor and readiness contract. Its snapshot
uses `EpollInterest` for requested readable and writable events; dispatch receives `EpollReadyEvent` values that
preserve readiness flags and tokens from `LinuxEpoll`. The loop also exposes its next transport deadline. The loop
continues to own socket processing and both queues. Schedulers only refresh registrations, wait, and dispatch readiness
or timer wakeups.

The event-loop and dedicated-thread sketches are:

```cpp
struct WaitableDescriptor {
    int file_descriptor; // borrowed from EventLoopInterface
    EpollInterest interest;
    std::uint64_t token;
};

class EventLoopInterface : public BackgroundThreadInterface {
public:
    virtual std::vector<WaitableDescriptor> descriptor_snapshot() const = 0;
    virtual void dispatch_ready_events(std::span<const EpollReadyEvent> events) = 0;
    virtual std::optional<std::chrono::steady_clock::time_point> get_next_deadline() const = 0;
};

class BackgroundThreadImpl final : public BackgroundThreadInterface {
public:
    BackgroundThreadImpl(std::unique_ptr<EventLoopInterface> event_loop,
                         std::unique_ptr<LinuxEpoll> epoll,
                         ThreadFactory& thread_factory);

    void start(); // called after the loop and its queue endpoints are ready

    // Context-facing operations delegate to event_loop.
    BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline) override;
    bool enqueue_outbound_messages(OutboundBatch& messages) override;
    bool enqueue_outbound_message(OutboundMessage& message) override;
    InboundBatch dequeue_inbound_messages() override;
    void request_shutdown(std::chrono::steady_clock::time_point deadline) noexcept override;

private:
    void run_scheduler();

    std::unique_ptr<EventLoopInterface> event_loop;
    std::unique_ptr<LinuxEpoll> epoll;
    std::vector<std::unique_ptr<EpollRegistration>> registrations;
    std::unique_ptr<Thread> thread;
};
```

`BackgroundThreadImpl` creates its `Thread` through `ThreadFactory` without starting it. `start()` starts the task only
after setup; `ContextManager` invokes it after the loop and queue endpoints are fully initialized. The task refreshes
`registrations` from `descriptor_snapshot()`, waits in `LinuxEpoll` until readiness or `get_next_deadline()`, and passes
readiness events to `dispatch_ready_events()`. On a timer wakeup it dispatches an empty event span so the loop can
process deadlines. The wrapper delegates every Context-facing operation, including
`request_shutdown(deadline)`, to the loop. It joins the thread before releasing the loop or its registrations.

The event loop can be scheduled directly by a thread pool through `EventLoopInterface`; the pool scheduler uses the
same snapshot, readiness, and deadline contract without a `BackgroundThreadImpl` wrapper. Enqueue operations are
non-blocking; success transfers ownership to the outbound queue and failure leaves the caller's messages unchanged.
Dequeue transfers all currently available verified messages to Context. `wait_until()` reports inbound availability,
shutdown, deadline expiry, or the latched terminal error. The shutdown deadline parameter makes the Context-owned
bounded policy explicit.

`ContextImpl` requests shutdown through the interface and never sees the thread or its native handle. Tests inject a
`BackgroundThreadInterface` mock at the Context boundary and can separately test `EventLoopInterface` readiness
handling without starting a native thread.

## Interaction

![Background-thread message interaction](background_thread_interaction.svg)

The [Mermaid source](background_thread_interaction.mmd) is the source of truth for this interaction diagram.

For the call-by-call sequence between `BackgroundThreadImpl` and `EventLoop`, see
[BackgroundThreadImpl and EventLoop Interaction](background_thread_event_loop_interaction.md).
