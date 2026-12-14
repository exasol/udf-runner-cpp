# Background I/O

## Context and goals

### Purpose
Background I/O moves framed protocol messages between one worker-facing `Context` and its connected socket while allowing a scheduler to wait for transport readiness.

### Scope
This component owns socket processing, framing state, cross-thread message queues, readiness handling, and transport shutdown; worker-facing stream dispatch is defined by the [Context component](context.md), while wire rules remain in the [low-level protocol](../protocol/low_level/protocol.md).

## Constraints and strategy

### Context boundary
`ContextImpl` accesses background work only through `BackgroundThreadInterface` and does not own the socket, queues, scheduler, epoll registrations, or thread.

### Scheduler boundary
The scheduler owns blocking readiness waits and registration refresh; `EventLoop` owns socket state, queue behavior, readiness dispatch, and transport deadlines.

### Non-blocking transport
The event loop uses non-blocking socket operations, handles `EINTR` as retryable and `EAGAIN` or `EWOULDBLOCK` as a return to readiness waiting, and bounds per-cycle read and write work so activity in one direction does not starve the other.

## Structure

### Component relationships
`BackgroundThreadImpl` exposes the event loop to `ContextImpl` and schedules it on a dedicated thread, while a future pool scheduler can schedule the same event-loop contract directly; the [ownership diagram source](background_thread_ownership.mmd) is the source of truth for the [rendered component model](background_thread_ownership.svg).

### Queue ownership
`EventLoop` owns both queue objects for their full lifetime; the outbound queue carries worker-produced messages to socket processing, and the inbound queue carries verified messages or terminal events back to Context.

### Class: BackgroundThreadInterface

#### Context and goals

##### Responsibility
`BackgroundThreadInterface` is the Context-facing boundary for waiting, transferring messages, and requesting bounded shutdown.

#### Constraints and strategy

##### Queue encapsulation
The interface hides queue types and socket or thread implementation details from Context.

#### Structure

##### Interface relationship
`ContextImpl` depends on the interface, and `BackgroundThreadImpl` provides its dedicated-thread implementation as shown in the [component relationship diagram](#component-relationships).

#### Interfaces

##### Context-facing C++ contract
The interface reports inbound availability and terminal state while preserving outbound ownership on failed enqueue.

```cpp
class BackgroundThreadInterface {
public:
    virtual ~BackgroundThreadInterface() = default;
    virtual BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline) = 0;
    virtual bool enqueue_outbound_messages(OutboundBatch& messages) = 0;
    virtual bool enqueue_outbound_message(OutboundMessage& message) = 0;
    virtual InboundBatch dequeue_inbound_messages() = 0;
    virtual void request_shutdown(std::chrono::steady_clock::time_point deadline) noexcept = 0;
};
```

#### Behavior

##### Wait and transfer
`wait_until()` waits on the inbound queue. If it removes a verified message, it stages that entry inside `BackgroundThreadImpl` and reports `InboundAvailable`; the next `dequeue_inbound_messages()` returns the staged entry first, then drains other available verified messages. A terminal queue entry is latched and reported as `ShutdownRequested`, never returned as a protocol view. Dequeue also latches a terminal entry if it encounters one while draining. Enqueue transfers ownership only when it succeeds.

#### Cross-cutting concepts and decisions

##### Deadline
Finite waits use one absolute `steady_clock` deadline so nested queue waits do not restart the caller's time budget.

#### Quality and risks

##### Terminal event delivery
Terminal results wake the same inbound wait path as messages but remain typed background events and never become protocol views.

### Class: EventLoopInterface

#### Context and goals

##### Responsibility
`EventLoopInterface` combines the Context-facing transfer contract with the descriptor, readiness, and deadline contract consumed by schedulers.

#### Constraints and strategy

##### Scheduler neutrality
The interface supports a dedicated-thread scheduler and a future thread-pool scheduler without moving socket or queue ownership into either scheduler.

#### Structure

##### Descriptor snapshot
The loop exposes borrowed descriptors with readiness interests and stable tokens; the scheduler uses the snapshot to reconcile its registrations.

#### Interfaces

##### Event-loop C++ contract
The event loop publishes readiness requests and receives readiness events without exposing its owned transport state.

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
```

#### Behavior

##### Readiness dispatch
The scheduler passes readiness flags and descriptor tokens unchanged to `dispatch_ready_events()`; an empty event span represents a timer wakeup so the loop can process expired deadlines.

#### Cross-cutting concepts and decisions

##### Descriptor identity
Tokens identify descriptors across scheduler waits, while the event loop remains the authority for interpreting readiness and changing interests.

#### Quality and risks

##### Snapshot reconciliation
The scheduler refreshes registrations before each wait so descriptors added, removed, or changed by the loop are reflected before it blocks.

### Class: BackgroundThreadImpl

#### Context and goals

##### Responsibility
`BackgroundThreadImpl` delegates the Context-facing operations to its owned event loop and runs the dedicated-thread scheduler.

#### Constraints and strategy

##### Ownership
The implementation owns the `EventLoopInterface`, Linux epoll instance, registrations, and `Thread`; the thread is created through the [thread factory](thread_factory.md) and joined before any state used by its task is released.

#### Structure

##### Scheduler composition
The wrapper owns the dedicated scheduler path, while a future pool scheduler can own and schedule the event loop directly through its interface.

#### Interfaces

##### Context-facing contract
Its public operations are the [BackgroundThreadInterface contract](#context-facing-interface); scheduler-only calls use the [EventLoopInterface contract](#event-loop-interface-contract).

#### Behavior

##### Thread startup
Construction creates the task without starting it; `ContextManager` starts the thread only after the socket, loop, and queue endpoints are fully initialized.

#### Cross-cutting concepts and decisions

##### No detached shutdown
A timed-out wait or join does not detach the task or release state it can still access.

#### Quality and risks

##### Startup failure
A thread-start failure is reported to `ContextManager`, which does not publish a usable Context.

### Class: EventLoop

#### Context and goals

##### Responsibility
`EventLoop` owns one connection's transport processing and implements the event-loop contract used by Context and the scheduler.

#### Constraints and strategy

##### Worker isolation
The loop never calls worker code and never blocks while publishing inbound messages.

#### Structure

##### Transport state
The loop owns its connected non-blocking [Socket](socket.md), frame decoder, receive buffer, pending partial writes, protocol connection state, transport deadlines, and both queue objects.

#### Interfaces

##### Event-loop contract
Its externally visible calls are defined by the [EventLoopInterface contract](#event-loop-interface-contract).

#### Behavior

##### Message processing
The loop reads arbitrary byte fragments, retains incomplete frames, publishes complete verified messages in order, serializes outbound logical messages into frames, and preserves FIFO order across partial writes.

#### Cross-cutting concepts and decisions

##### Allocator use
The loop acquires one allocator for each inbound message from the [per-Context allocator pool](allocator_pool.md); each published buffer carries its release ownership with the message.

#### Quality and risks

##### First terminal error
Malformed framing and terminal transport failures latch the first `ErrorInfo`, stop ordinary I/O, and notify inbound waiters.

## Interfaces

### Context-facing-interface
`ContextImpl` waits for inbound work, transfers outbound batches, drains available inbound entries, and requests shutdown through the [BackgroundThreadInterface declaration](#context-facing-c-contract).

### Event-loop-interface-contract
`EventLoopInterface` extends the Context-facing operations with the [descriptor and readiness declaration](#event-loop-c-contract) consumed by schedulers.

### Child component contracts
`BackgroundThreadImpl` uses [LinuxEpoll](epoll.md), [Thread](thread_factory.md), [Socket](socket.md), and the [allocator pool](allocator_pool.md) through their component contracts.

## Behavior

### Startup-and-readiness
The dedicated scheduler starts only after ContextManager has initialized the loop and queue endpoints, then reconciles registrations, waits until readiness or the next deadline, and dispatches readiness or timer wakeups to the loop.

```mermaid
sequenceDiagram
  participant M as ContextManager
  participant B as BackgroundThreadImpl
  participant T as Thread
  participant E as EventLoop
  participant P as LinuxEpoll
  M->>B: start after loop and queues are ready
  B->>T: start scheduler task
  loop until shutdown
    B->>E: descriptor_snapshot()
    B->>E: get_next_deadline()
    B->>P: reconcile registrations and wait
    P-->>B: readiness events or timeout
    B->>E: dispatch_ready_events(events)
  end
```

### Descriptor readiness
The socket is watched for readable, error, and hangup events; writable interest is enabled only while encoded bytes remain pending, and the outbound queue notification descriptor is watched for readability.

### Queue wakeup race
Before blocking, the loop drains available outbound work and checks the queue again after updating interests; an enqueue before the check is observed by the loop, while an enqueue after it wakes the scheduler through the waitable queue's eventfd.

### Read and write ordering
When socket and outbound readiness arrive together, the loop records terminal socket errors, processes readable bytes and publishes complete inbound messages, processes outbound messages and pending writes, then rechecks terminal state and available work before sleeping; the [message interaction source](background_thread_interaction.mmd) and [rendered sequence](background_thread_interaction.svg) show the queue-to-socket path.

### Worker interaction
`ContextImpl` sends through the background interface, receives after an inbound queue wakeup, and requests a bounded close exchange; the [worker interaction source](background_thread_worker_interaction.mmd) and [rendered sequence](background_thread_worker_interaction.svg) show that handoff.

### Scheduler interaction
The scheduler refreshes event-loop descriptor interests, waits through epoll until readiness or a deadline, dispatches events, and joins its thread before releasing the loop; the [scheduler interaction source](background_thread_scheduler_interaction.mmd) and [rendered sequence](background_thread_scheduler_interaction.svg) show this lifecycle.

The sketch shows the scheduler call order. `scheduler_lifecycle_active` is a conceptual lifecycle condition, not an `EventLoopInterface` method; registration reconciliation and deadline-to-timeout conversion follow the [epoll contract](epoll.md) and the [event-loop descriptor contract](#event-loop-interface-contract).

```cpp
void BackgroundThreadImpl::run_scheduler()
{
    while (scheduler_lifecycle_active) {
        refresh_registrations(event_loop->descriptor_snapshot());
        const auto timeout = timeout_until(event_loop->get_next_deadline());

        std::vector<EpollReadyEvent> events(maximum_events);
        epoll->wait(events, timeout);

        // An empty event span also dispatches timer wakeups.
        event_loop->dispatch_ready_events(events);
    }
}
```

### Shutdown-and-failure
Context owns protocol shutdown policy: it stops new worker messages, queues the required close message, and calls `request_shutdown()` with an absolute deadline; the loop completes the close exchange or deadline, and the wrapper joins its thread before releasing the loop or its resources.

```mermaid
stateDiagram-v2
  [*] --> Constructed
  Constructed --> Started: ContextManager starts after setup
  Started --> Running
  Running --> StopRequested: request_shutdown(deadline)
  Running --> Failed: terminal I/O or protocol failure
  StopRequested --> Joined: close exchange or deadline
  Failed --> Joined: preserve first error
  Constructed --> StartupFailed: thread start fails
  StartupFailed --> [*]
  Joined --> [*]
```

### Protocol boundary
The loop transports protocol frames and verified messages; call close order, stream dispatch, and protocol-level flow control are defined by the [Context component](context.md) and the [protocol documents](../protocol/low_level/protocol.md).

## Cross-cutting concepts and decisions

### Queue contract
The outbound queue is a waitable `SpscQueue<OutboundMessage>` whose eventfd wakes the scheduler, while the inbound queue is an unbounded blocking reader-writer queue that grows dynamically and blocks only when its consumer waits on an empty queue.

### Ownership transfer
Successful outbound enqueue transfers message ownership to the event loop; failed enqueue leaves the caller's messages unchanged, and inbound dequeue transfers all available verified messages to Context.

### Terminal event representation
The inbound queue entry distinguishes verified protocol messages from `BackgroundThreadResult`; the loop publishes a terminal entry to wake a blocked Context without synthesizing a protocol message.

### Scheduler alternatives
The initial scheduler uses a dedicated thread and Linux epoll; a thread-pool scheduler may schedule `EventLoopInterface` directly while retaining the same descriptor and readiness contract.

## Quality and risks

### Fairness
Each event-loop cycle bounds read and write work so sustained input or output does not starve the opposite direction.

### Queue growth
The inbound queue is unbounded so the event loop does not block while publishing verified messages; memory limits and protocol size limits remain owned by their relevant contracts.

### Shutdown deadline
The absolute deadline bounds the close exchange without detaching a still-running thread or releasing state it may access.
