# Allocator Pool Design

## Purpose and boundary

Each `Context` owns an abstract `AllocatorPool`. The `EventLoop` uses that pool to allocate storage for inbound
messages. This document defines the pool, allocator, and buffer-release contracts. The event loop's socket handling,
queues, and scheduling are defined in the [background-thread design](background_thread_design.md).

The pool does not prescribe a concrete allocator or arena implementation. An allocator may own or refer to an arena,
but that choice remains internal to the allocator.

## Pool and allocator use

The pool belongs to one `Context` and is not shared between contexts. `EventLoop` passes the pool to
`InboundMessageReceiver`; its factory acquires one allocator and reads the global-lifetime policy for each message,
then injects both into that message's `IncrementalReceiver`. The receiver does not retain or call the pool.
`BackgroundThreadImpl` only owns and schedules the loop and does not use the pool itself.

The factory acquires one allocator for each new message reader. The reader uses that allocator for every inline buffer
belonging to the message, including messages with multiple buffers, and does not reuse it for another message. Once the
message is complete, the Arrow pool buffers and their collection-level allocator lifetime owner transfer with the
message.

The inbound `BlockingReaderWriterQueue` only stores and transfers completed message entries. It does not use the
allocator pool or allocate message buffers.

## Allocator interfaces and buffer release

An allocator implements two interfaces with separate roles:

- `MessageBufferReleaser` releases non-RecordBatch message buffers.
- Arrow's `arrow::MemoryPool` serves Arrow allocations. An Arrow `RecordBatch` may retain or use this interface when
  its ownership requires it.

Inbound inline data uses Arrow pool buffers allocated from that message's `Allocator`. Each pool buffer keeps a
non-owning `arrow::MemoryPool*` for deallocation and calls `Free` with its address, allocated size, and alignment when
destroyed. Its owning `ReceivedInlineBuffers` collection must keep the allocator object alive until all of its buffers
have been destroyed. The collection does not retain a shared `arrow::MemoryPool` handle; for a non-global allocator,
it retains one `std::shared_ptr<MessageBufferReleaser>` to keep the same `Allocator` object alive. The collection
declares this owner before its vector of buffers so the buffers are destroyed first. `MessageBufferReleaser::Free` and
`arrow::MemoryPool::Free` have the same signature, so `Allocator::Free` satisfies both interfaces.

The pool reports whether its allocators have global lifetime:

- For a global-lifetime allocator, `ReceivedInlineBuffers` has no shared releaser owner; the pool's lifetime
  guarantee keeps the buffer's non-owning pool pointer valid.
- Otherwise, `ReceivedInlineBuffers` retains a shared releaser until after its last Arrow pool buffer is destroyed.

The conceptual C++ contracts are:

```cpp
class MessageBufferReleaser
{
public:
    virtual ~MessageBufferReleaser() = default;
    virtual void Free(std::uint8_t* buffer, std::int64_t size, std::int64_t alignment) = 0;
};

class Allocator : public MessageBufferReleaser, public arrow::MemoryPool
{
public:
    ~Allocator() override = default;
};

class AllocatorPool
{
public:
    virtual ~AllocatorPool() = default;
    [[nodiscard]] virtual std::shared_ptr<Allocator> acquire() = 0;
    [[nodiscard]] virtual bool allocators_have_global_lifetime() const noexcept = 0;
};
```

Allocation and Arrow memory-pool operations remain available through `arrow::MemoryPool`. An Arrow `RecordBatch` may
retain a `std::shared_ptr<arrow::MemoryPool>` separately when its ownership requires it. `ReceivedInlineBuffers` does
not retain a shared memory-pool handle; it uses the `MessageBufferReleaser` owner only to keep a non-global allocator
alive for its Arrow pool buffers.
