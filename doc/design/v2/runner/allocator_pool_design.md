# Allocator Pool Design

## Purpose and boundary

Each `Context` owns an abstract `AllocatorPool`. The `EventLoop` uses that pool to allocate storage for inbound
messages. This document defines the pool, allocator, and buffer-release contracts. The event loop's socket handling,
queues, and scheduling are defined in the [background-thread design](background_thread_design.md).

The pool does not prescribe a concrete allocator or arena implementation. An allocator may own or refer to an arena,
but that choice remains internal to the allocator.

## Pool and allocator use

The pool belongs to one `Context` and is not shared between contexts. `EventLoop` acquires one allocator for each
inbound message and uses that allocator for the frame body and every inline buffer belonging to the message. It does
not reuse an allocator for another message. After message reception completes, the EventLoop preserves the allocator's
lifetime for any buffers that still depend on it.

## Allocator interfaces and buffer release

An allocator implements two interfaces with separate roles:

- `MessageBufferReleaser` releases non-RecordBatch message buffers.
- Arrow's `arrow::MemoryPool` serves Arrow allocations. An Arrow `RecordBatch` may retain or use this interface when
  its ownership requires it.

The frame body and inbound inline data use allocations from that message's `Allocator`. The frame is held by a custom
deleter that calls `MessageBufferReleaser::Free` with its address, allocated size, and alignment. That deleter always
retains a `std::shared_ptr<MessageBufferReleaser>` to the allocator, including when its lifetime is global, so the
frame allocation can be released through the allocator. Inline data uses Arrow pool buffers. Each pool buffer keeps a
non-owning `arrow::MemoryPool*` for deallocation and calls `Free` with its address, allocated size, and alignment when
destroyed. `MessageBufferReleaser::Free` and `arrow::MemoryPool::Free` have the same signature, so `Allocator::Free`
satisfies both interfaces.

The pool reports whether its allocators have global lifetime:

- For a global-lifetime allocator, the EventLoop may omit a shared releaser for Arrow pool buffers; the pool's lifetime
  guarantee keeps their non-owning pool pointers valid. The frame deleter still keeps a shared releaser to call `Free`.
- Otherwise, the EventLoop retains a shared releaser until after the last Arrow pool buffer using that allocator is
  destroyed. The frame deleter independently retains its shared releaser until frame storage is released.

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
retain a `std::shared_ptr<arrow::MemoryPool>` separately when its ownership requires it. The frame deleter and the
EventLoop's ownership of Arrow pool buffers keep the releaser alive for the cleanup operations each allocation needs.
