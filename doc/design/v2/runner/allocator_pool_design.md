# Allocator Pool Design

## Purpose and boundary

Each `Context` owns an abstract `AllocatorPool`. The `EventLoop` uses that pool to allocate storage for inbound
messages. This document defines the pool, allocator, and buffer-release contracts. The event loop's socket handling,
queues, and scheduling are defined in the [background-thread design](background_thread_design.md).

The pool does not prescribe a concrete allocator or arena implementation. An allocator may own or refer to an arena,
but that choice remains internal to the allocator.

## Pool and allocator use

The pool belongs to one `Context` and is not shared between contexts. `EventLoop` acquires one allocator for each
inbound message and uses that allocator for every inline buffer belonging to the message. It does not reuse an
allocator for another message. After message reception completes, the EventLoop preserves the allocator's lifetime
for any buffers that still depend on it.

## Allocator interfaces and buffer release

An allocator implements two interfaces with separate roles:

- `MessageBufferReleaser` releases non-RecordBatch message buffers.
- Arrow's `arrow::MemoryPool` serves Arrow allocations. An Arrow `RecordBatch` may retain or use this interface when
  its ownership requires it.

Inbound inline data uses Arrow pool buffers allocated from that message's `Allocator`. Each pool buffer keeps a
non-owning `arrow::MemoryPool*` for deallocation and calls `Free` with its address, allocated size, and alignment when
destroyed. The EventLoop keeps the allocator object alive until all buffers that depend on it have been destroyed.
For a non-global allocator, it retains one `std::shared_ptr<MessageBufferReleaser>` to keep the same `Allocator`
object alive. `MessageBufferReleaser::Free` and `arrow::MemoryPool::Free` have the same signature, so
`Allocator::Free` satisfies both interfaces.

The pool reports whether its allocators have global lifetime:

- For a global-lifetime allocator, the EventLoop does not need to retain a shared releaser solely for Arrow pool
  buffers; the pool's lifetime guarantee keeps their non-owning pool pointers valid.
- Otherwise, the EventLoop retains a shared releaser until after the last Arrow pool buffer using that allocator is
  destroyed.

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
retain a `std::shared_ptr<arrow::MemoryPool>` separately when its ownership requires it. The EventLoop's ownership of
message buffers only needs to keep a non-global allocator alive until its Arrow pool buffers are destroyed.
