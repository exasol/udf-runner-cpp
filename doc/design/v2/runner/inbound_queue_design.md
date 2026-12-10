# InboundQueue Design

## Context and goals

### Scheduler-to-Context boundary
The [InboundQueue class contract](#class-inboundqueue) defines the scheduler producer and Context
consumer boundary.

### Terminal-result responsibility
The [terminal-result retention contract](#terminal-result-retention) defines how the queue
classifies and retains observed terminal entries.

## Constraints and strategy

### Producer and consumer roles
The scheduler is the sole producer and Context is the sole consumer; FIFO order is preserved, and
the scheduler publishes no messages after a terminal result.

## Structure

### Queue data flow
The queue stores verified messages and terminal results in one FIFO, while Context consumes messages
in order and latches the first observed terminal result.

![InboundQueue structure](inbound_queue_structure.svg)

[Mermaid source](inbound_queue_structure.mmd)

### Class: InboundQueue

#### Context and goals

##### Inbound entry boundary
`InboundQueue` owns inbound classification over `WaitableBlockingQueue` , exposing verified messages
and terminal results to the scheduler/Context boundary.

#### Constraints and strategy

##### FIFO terminal ordering
A terminal entry follows all previously published messages, is consumed when observed, and prevents
later scheduler publication.

#### Structure

##### Queue and latch ownership
The queue owns the wrapper queue and a Context-thread-only optional terminal-result latch.

```mermaid
classDiagram
    class InboundQueue
    class WaitableBlockingQueue
    class InboundQueueEntry
    class BackgroundThreadResult
    InboundQueue *-- WaitableBlockingQueue
    InboundQueue ..> InboundQueueEntry
    InboundQueueEntry ..> BackgroundThreadResult
```

#### Interfaces

##### InboundQueue C++ contract
Scheduler-only enqueue operations publish messages and terminal results; Context-only operations
wait until a deadline and drain a batch.

```cpp
using InboundQueueEntry = std::variant<InboundMessage, BackgroundThreadResult>;

class InboundQueue final {
public:
    bool enqueue_message(InboundMessage&& message); // Scheduler thread only.
    bool enqueue_terminal_result(BackgroundThreadResult result); // Scheduler thread only.
    [[nodiscard]] BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline); // Context thread only.
    [[nodiscard]] InboundBatch dequeue_messages(); // Context thread only.

private:
    WaitableBlockingQueue<InboundQueueEntry> entries_;
    std::optional<BackgroundThreadResult> observed_terminal_result_; // Context thread only.
};
```

##### Wrapper contract
`WaitableBlockingQueue` supplies the staged-entry behavior described by its
[wait, dequeue, and drain contract](waitable_blocking_queue_design.md#wait-dequeue-and-drain-contract)
.

#### Behavior

##### Wait result classification
`wait_until()` returns a previously observed terminal result first; otherwise it returns
`InboundAvailable` for a staged message, latches and returns a terminal entry, or returns
`DeadlineExpired` when the wait times out.

##### Message draining
`dequeue_messages()` drains available messages into `InboundBatch` ; if it encounters a terminal
entry, it consumes and latches that result without exposing it as a protocol message.

#### Cross-cutting concepts and decisions

##### Thread access
Only the wrapped queue crosses threads under its SPSC contract; the scheduler calls enqueue methods,
and Context alone waits, drains, and accesses the terminal-result latch.

#### Quality and risks

##### Terminal-result retention
Once observed, the terminal result remains available to every later wait even though its queue entry
has been consumed; FIFO ordering ensures earlier messages are drained first.

## Interfaces

### Context-facing result contract
`BackgroundThreadImpl` forwards Context-facing calls through the same queue contract used by direct
thread-pool access to EventLoop; the [InboundQueue C++ contract](#inboundqueue-c-contract) is
authoritative for operations and thread ownership.

## Behavior

### Terminal and message order
The [wait result classification](#wait-result-classification) and
[message draining](#message-draining) concerns define the complete ordering contract for messages
and terminal results.

## Cross-cutting concepts and decisions

### Queue implementation boundary
Higher-level EventLoop designs depend on the [InboundQueue contract](#class-inboundqueue) , while
[WaitableBlockingQueue](waitable_blocking_queue_design.md#class-waitableblockingqueue) owns staging
details.

## Quality and risks

### Queue completion contract
The scheduler publishes the terminal entry after all valid messages and then stops publishing,
ensuring Context observes the terminal result only after prior messages.
