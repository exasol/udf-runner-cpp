# WaitableBlockingQueue Design

## Context and goals

### Wait-then-drain adapter
The [WaitableBlockingQueue class contract](#class-waitableblockingqueue) defines the wait-then-drain
behavior over Moodycamel's blocking SPSC queue.

### Inbound consumer
[InboundQueue](inbound_queue_design.md#class-inboundqueue) uses this wrapper as storage and wait
primitive; higher-level designs depend on the inbound queue contract.

## Constraints and strategy

### SPSC access contract
The wrapper preserves the underlying single-producer, single-consumer access pattern, and only the
consumer accesses the staged entry.

## Structure

### Wait-then-drain data flow
The consumer receives the wrapper-owned staged value from a blocking wait and removes that value
before draining later entries from the underlying queue.

![WaitableBlockingQueue structure](waitable_blocking_queue_structure.svg)

[Mermaid source](waitable_blocking_queue_structure.mmd)

### Class: WaitableBlockingQueue

#### Context and goals

##### Queue adaptation
`WaitableBlockingQueue<T>` combines blocking or timed waiting with nonblocking draining while
preserving the underlying SPSC queue's producer and consumer roles.

#### Constraints and strategy

##### Staged entry access
Only the consumer reads or removes the staged entry, so the wrapper adds no synchronization around
that slot.

#### Structure

##### Wrapper ownership
The wrapper owns the Moodycamel queue and one optional cached entry; the cached entry exists only
between a successful blocking wait and its consumption or wrapper destruction.

```mermaid
classDiagram
    class WaitableBlockingQueue~T~
    class BlockingReaderWriterQueue~T~
    class StagedEntry~T~
    WaitableBlockingQueue *-- BlockingReaderWriterQueue
    WaitableBlockingQueue *-- StagedEntry
```

#### Interfaces

##### Wait, dequeue, and drain contract
`enqueue()` transfers an entry to the underlying queue, `wait_dequeue_until()` returns a pointer to
a staged entry or null on timeout, and `try_dequeue()` consumes the staged entry before attempting
the underlying queue.

```cpp
template <typename T>
class WaitableBlockingQueue final {
public:
    bool enqueue(T&& entry);
    [[nodiscard]] const T* wait_dequeue_until(
        std::optional<std::chrono::steady_clock::time_point> deadline);
    [[nodiscard]] bool try_dequeue(T& entry);

private:
    third_party::moodycamel::BlockingReaderWriterQueue<T> queue_;
    std::optional<T> staged_entry_;
};
```

##### Upstream wait operations
With no deadline, `wait_dequeue_until()` uses an indefinite blocking dequeue; with a deadline, it
uses a timed blocking dequeue, as documented by
[Moodycamel](https://github.com/cameron314/readerwriterqueue#use) .

#### Behavior

##### Staging an entry
If no value is staged, the blocking wait dequeues one from the underlying queue and returns a
pointer to the wrapper-owned copy; if a value is already staged, the next wait returns it
immediately.

##### Consuming an entry
`try_dequeue()` moves the cached entry to its output first and delegates to the underlying queue
only when the staged slot is empty.

#### Cross-cutting concepts and decisions

##### Producer and consumer ownership
The producer enqueues entries, while the consumer alone calls `wait_dequeue_until()` and
`try_dequeue()` ; the wrapper adds no notification descriptor, so a Context consumer blocks on the
queue itself.

#### Quality and risks

##### Staged pointer lifetime
The returned pointer remains valid until `try_dequeue()` consumes the staged item or the wrapper is
destroyed, so callers cannot retain it across either operation.

## Interfaces

### InboundQueue dependency
The [InboundQueue design](inbound_queue_design.md#terminal-result-retention) owns terminal-result
handling and producer/consumer use of this wrapper.

## Behavior

### Cached-first drain
The [consume an entry](#consuming-an-entry) concern defines how staged entries preserve
wait-then-drain order.

## Cross-cutting concepts and decisions

### Higher-level queue ownership
The wrapper owns only storage and staging; `InboundQueue` owns inbound message classification and
terminal-result semantics.

## Quality and risks

### Pointer access boundary
The pointer returned by the wait operation belongs to the wrapper and is invalidated by consumption
or wrapper destruction.
