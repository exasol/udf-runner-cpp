# WaitableBlockingQueue Design

## Context and goals

### Purpose and scope
`WaitableBlockingQueue<T>` adapts Moodycamel's blocking SPSC queue for a wait-then-drain interface. Its blocking wait
dequeues one entry from the underlying queue, so the wrapper retains that entry for the next non-blocking dequeue.
`InboundQueue` uses this wrapper as its storage and wait primitive; higher-level designs depend on the inbound queue
contract rather than the wrapper details.


## Constraints and strategy

### Governing constraints
The wrapper preserves the underlying queue’s single-producer, single-consumer contract. Only the consumer touches the staged entry.

## Structure

### Wait-then-drain data flow
The blocking wait stages one dequeued item in the wrapper. Subsequent draining consumes that staged item before reading
later entries from the underlying queue.

![WaitableBlockingQueue structure](waitable_blocking_queue_structure.svg)

[Mermaid source](waitable_blocking_queue_structure.mmd)

## Interfaces

### Interface

```cpp
template <typename T>
class WaitableBlockingQueue final {
public:
    bool enqueue(T&& entry);

    // Blocks until an entry is available, or returns nullptr when the deadline expires.
    [[nodiscard]] const T* wait_dequeue_until(
        std::optional<std::chrono::steady_clock::time_point> deadline);

    // Removes the cached entry first, then tries the underlying queue.
    [[nodiscard]] bool try_dequeue(T& entry);

private:
    third_party::moodycamel::BlockingReaderWriterQueue<T> queue_;
    std::optional<T> staged_entry_;
};
```

`enqueue()` transfers an entry to the underlying queue. `wait_dequeue_until()` uses an indefinite blocking dequeue
when no deadline is supplied and a timed blocking dequeue otherwise. The returned pointer refers to the wrapper's
cached entry; it is null only when the deadline expires. If an entry is already cached, a subsequent wait returns that
entry immediately. The pointer remains valid until `try_dequeue()` consumes the cached entry or the wrapper is
destroyed.

`try_dequeue()` moves the cached entry to its output first. When no entry is cached, it delegates to the underlying
queue's non-blocking dequeue. This preserves the wait-then-drain behavior even though the blocking dequeue has already
removed the entry from the underlying queue. Moodycamel's blocking queue supplies the blocking and timed dequeue
operations; see the [upstream queue documentation](https://github.com/cameron314/readerwriterqueue#use).

## Behavior

### Staged entry behavior
A blocking wait removes one item from the underlying queue and returns a pointer to the wrapper-owned staged value.
Draining moves that value out first, then continues with nonblocking dequeue operations.

## Cross-cutting concepts and decisions

### Ownership and access

The wrapper owns both the Moodycamel queue and its optional cached entry. It preserves the queue's single-producer,
single-consumer access pattern: the producer enqueues entries, and the consumer alone calls `wait_dequeue_until()` and
`try_dequeue()`. Only the consumer accesses the cached entry, so the wrapper adds no synchronization around that slot.
The wrapper adds no notification descriptor; a Context consumer blocks on the queue itself. See the
[InboundQueue design](inbound_queue_design.md#waiting-and-draining) for the inbound-specific API, terminal-result
handling, and thread ownership built on this wrapper.

## Quality and risks

### Pointer lifetime
The pointer returned by `wait_dequeue_until()` remains valid until the consumer removes the staged item or destroys the
wrapper; callers must not retain it across either operation.
