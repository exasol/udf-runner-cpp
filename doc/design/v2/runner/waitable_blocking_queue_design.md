# WaitableBlockingQueue Design

`WaitableBlockingQueue<T>` adapts Moodycamel's blocking SPSC queue for a wait-then-drain interface. Its blocking wait
dequeues one entry from the underlying queue, so the wrapper retains that entry for the next non-blocking dequeue.
The EventLoop and BackgroundThread designs use the wrapper contract without depending on its storage implementation.

## Interface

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

## Ownership and access

The wrapper owns both the Moodycamel queue and its optional cached entry. It preserves the queue's single-producer,
single-consumer access pattern: the producer enqueues entries, and the consumer alone calls `wait_dequeue_until()` and
`try_dequeue()`. Only the consumer accesses the cached entry, so the wrapper adds no synchronization around that slot.
The wrapper adds no notification descriptor; a Context consumer blocks on the queue itself.

The inbound queue entry and specialization are:

```cpp
using InboundQueueEntry = std::variant<InboundMessage, BackgroundThreadResult>;
using InboundQueue = WaitableBlockingQueue<InboundQueueEntry>;
```

`EventLoop::wait_until()` classifies the entry returned by `wait_dequeue_until()` as inbound availability or shutdown.
`dequeue_inbound_messages()` later drains through `try_dequeue()`. The wrapper preserves the entry between those calls;
EventLoop owns terminal-result classification and latching.
