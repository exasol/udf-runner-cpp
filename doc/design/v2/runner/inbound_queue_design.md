# InboundQueue Design

## Context and goals

### Purpose and scope
`InboundQueue` is the inbound boundary between the EventLoop scheduler and Context. It owns inbound-specific behavior
on top of `WaitableBlockingQueue`: the scheduler publishes verified messages and terminal results, while Context waits
for inbound activity and drains verified messages. The queue classifies terminal entries and retains an observed
terminal result for subsequent waits, so `EventLoop` does not own Context-thread state or interpret inbound entries.


## Constraints and strategy

### Governing constraints
The scheduler is the sole producer and Context is the sole consumer. FIFO order is preserved, and a terminal result ends
scheduler publication.

## Structure

### Inbound queue data flow
The queue stores verified messages and terminal results in one FIFO. Context consumes messages in order and latches the
first terminal result for later waits.

![InboundQueue structure](inbound_queue_structure.svg)

[Mermaid source](inbound_queue_structure.mmd)

## Interfaces

### Interface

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

`WaitableBlockingQueue` provides the underlying SPSC storage and blocking wait; see its
[staged-entry behavior](waitable_blocking_queue_design.md#staged-entry-behavior) for the staged-entry behavior.
Scheduler-thread methods enqueue entries,
and Context-thread methods wait and drain them. Only the wrapped queue is accessed by both threads, through its SPSC
contract. The observed terminal result is Context-thread-only.

## Behavior

### Waiting and draining

`wait_until()` returns a previously observed terminal result before waiting. Otherwise, it waits until the deadline and
classifies the staged entry: an `InboundMessage` yields `InboundAvailable`, a `BackgroundThreadResult` is latched,
consumed from the wrapper, and returned, and a timeout yields `DeadlineExpired`. `dequeue_messages()` drains available
entries into an `InboundBatch`. If it encounters a terminal entry, it latches and consumes that result without
exposing it as a protocol message. Later waits return the latched result even though it has been consumed from the
queue. FIFO ordering ensures messages queued before the terminal entry are returned before the terminal result is
observed; the scheduler publishes no messages after a terminal result.

## Cross-cutting concepts and decisions

### Thread ownership
The scheduler publishes entries while Context alone waits, drains, and observes the terminal-result latch. FIFO ordering
keeps every previously published message visible before the terminal result.

## Quality and risks

### Terminal result retention
The terminal entry is consumed when first observed and retained in Context-thread state. Later waits return the same
result without requiring it to remain in the underlying queue.
