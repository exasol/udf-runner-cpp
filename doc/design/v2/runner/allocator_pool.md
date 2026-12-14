# Allocator pool

## Context and goals

### Purpose
The allocator pool supplies one message-scoped allocator to the event loop and keeps each allocator alive for as long as buffers allocated from it can still be released.

### Scope
This component defines allocator acquisition and release ownership; socket processing and message scheduling belong to [Background I/O](background_io.md#context-facing-interface), and Arrow C++ conversion belongs to the [Arrow bridge](arrow_bridge.md#memory-pool-lifetime).

## Constraints and strategy

### Allocation strategy boundary
The pool chooses allocator instances but does not prescribe whether an allocator owns or refers to an arena or how it implements allocation.

### Context isolation
Each pool belongs to one `Context` and is not shared between contexts, so a connection's buffer lifetimes cannot extend another connection's allocator state.

## Structure

### Pool ownership relationships
`Context` owns the pool, `EventLoop` acquires message allocators directly, and each published buffer carries the release ownership needed beyond the event loop's message processing.

```mermaid
classDiagram
  class Context
  class AllocatorPool
  class EventLoop
  class Allocator
  class InboundMessage
  Context *-- AllocatorPool
  AllocatorPool o-- Allocator : acquire()
  EventLoop --> AllocatorPool : acquire per message
  EventLoop --> InboundMessage : publishes buffers and releasers
```

### Class: AllocatorPool

#### Context and goals

##### Responsibility
`AllocatorPool` creates or supplies allocators and reports whether their lifetime is guaranteed independently of individual messages.

#### Constraints and strategy

##### Pool lifetime
The pool outlives the event loop and all connection-owned work that can acquire from it.

#### Structure

##### Allocator selection
The pool exposes an allocator as a shared owner because non-global allocators may need to survive after a message is published.

```mermaid
classDiagram
  class AllocatorPool
  class Allocator
  AllocatorPool --> Allocator : shared_ptr from acquire()
```

#### Interfaces

##### C++ contract
The contract separates allocator acquisition from the pool's global-lifetime guarantee.

```cpp
class AllocatorPool {
public:
    virtual ~AllocatorPool() = default;
    [[nodiscard]] virtual std::shared_ptr<Allocator> acquire() = 0;
    [[nodiscard]] virtual bool allocators_have_global_lifetime() const noexcept = 0;
};
```

#### Behavior

##### Message allocation
When `EventLoop` starts receiving one message, it calls `acquire()` once and uses that allocator for every buffer belonging to that message.

```mermaid
sequenceDiagram
  participant E as EventLoop
  participant P as AllocatorPool
  participant A as Allocator
  E->>P: acquire() at message start
  P-->>E: shared allocator A
  E->>A: allocate message buffers
  E-->>E: verify and publish message with release ownership
```

#### Cross-cutting concepts and decisions

##### Allocator-pool contract and lifetime
The pool's single-message acquisition and global-lifetime query are authoritative here; the [background I/O interface](background_io.md#context-facing-interface) owns the scheduling and publication sequence.

#### Quality and risks

##### Pool isolation
Per-context ownership prevents allocations and release actions from depending on another connection's teardown order.

### Class: Allocator

#### Context and goals

##### Responsibility
`Allocator` supplies memory to Arrow C++ and releases ordinary protocol-message buffers through project-owned interfaces.

#### Constraints and strategy

##### Dual allocation role
Arrow allocations use `arrow::MemoryPool`, while non-RecordBatch message owners retain only the project-owned `MessageBufferReleaser` contract.

#### Structure

##### Allocator interfaces
`Allocator` implements both interfaces so one `Free` operation serves both allocation families without exposing Arrow C++ to ordinary message-buffer owners.

```mermaid
classDiagram
  class MessageBufferReleaser
  class arrow_MemoryPool
  class Allocator
  Allocator ..|> MessageBufferReleaser
  Allocator ..|> arrow_MemoryPool
```

#### Interfaces

##### C++ contract
The allocator implements the project release operation and Arrow's memory-pool API, with one `Free` override satisfying both matching signatures.

```cpp
class Allocator : public MessageBufferReleaser, public arrow::MemoryPool {
public:
    ~Allocator() override = default;
};
```

#### Behavior

##### Message buffer release
Each ordinary message-buffer release action calls `Free` with the buffer address, allocated size, and alignment, then releases any retained allocator owner.

```mermaid
sequenceDiagram
  participant B as Message buffer owner
  participant R as Release action
  participant A as Allocator
  B->>R: destroy buffer owner
  R->>A: Free(address, size, alignment)
  R-->>R: release retained allocator owner
```

#### Cross-cutting concepts and decisions

##### Arrow pool lifetime
Arrow buffers may retain a non-owning `arrow::MemoryPool*`; the [Arrow bridge ownership contract](arrow_bridge.md#memory-pool-lifetime) keeps the allocator alive until the Arrow buffers are destroyed.

#### Quality and risks

##### Release ordering
Destroying an Arrow batch or C Data array before dropping its retained releaser prevents `Free` from using a destroyed allocator.

### Class: MessageBufferReleaser

#### Context and goals

##### Responsibility
`MessageBufferReleaser` is the project-owned lifetime and release boundary carried by non-RecordBatch message buffers and Arrow wrappers.

#### Constraints and strategy

##### API isolation
The releaser contract uses fixed-width byte and size types and does not expose Arrow C++ symbols.

#### Structure

##### Allocator relationship
`Allocator` implements the releaser contract, while buffer and Arrow wrappers retain either a shared releaser or a pool-guaranteed non-owning reference.

```mermaid
classDiagram
  class MessageBufferReleaser
  class Allocator
  class MessageBufferOwner
  Allocator ..|> MessageBufferReleaser
  MessageBufferOwner --> MessageBufferReleaser : invokes Free()
```

#### Interfaces

##### C++ contract
The release operation receives the original allocation address, size, and alignment.

```cpp
class MessageBufferReleaser {
public:
    virtual ~MessageBufferReleaser() = default;
    virtual void Free(std::uint8_t* buffer, std::int64_t size, std::int64_t alignment) = 0;
};
```

#### Behavior

##### Release ownership
For a global-lifetime allocator, a release action holds a non-owning releaser reference; otherwise it retains a `std::shared_ptr<MessageBufferReleaser>` until `Free` returns.

```mermaid
flowchart TD
  Start[Buffer ownership ends] --> Global{Allocator has global lifetime?}
  Global -->|yes| Borrowed[Use pool-guaranteed releaser reference]
  Global -->|no| Shared[Retain shared releaser owner]
  Borrowed --> Free[Call Free with address, size, alignment]
  Shared --> Free
  Free --> Done[Release action completes]
```

#### Cross-cutting concepts and decisions

##### Buffer-release ownership
The releaser never owns an ordinary message buffer itself; each buffer owner invokes it exactly once under the allocator lifetime rule defined by the pool.

#### Quality and risks

##### Allocator lifetime
The global-lifetime guarantee or retained shared owner prevents a release callback from dereferencing an allocator after its lifetime ends.

## Interfaces

### Event-loop dependency
`EventLoop` uses the pool through `acquire()` and `allocators_have_global_lifetime()` as defined in the [pool contract](#allocator-pool-contract-and-lifetime).

### Arrow ownership dependency
`ArrowArrayWrapper` and `RecordBatchWrapper` retain the releaser according to the [Arrow bridge lifetime contract](arrow_bridge.md#memory-pool-lifetime).

## Behavior

### Message buffer lifetime
The event loop acquires one allocator per inbound message, publishes each buffer with a release action, and leaves the pool's lifetime guarantee or the retained shared releaser responsible for keeping `Free` callable until that buffer is released.

```mermaid
sequenceDiagram
  participant E as EventLoop
  participant P as AllocatorPool
  participant Q as Inbound queue
  participant C as Context message owner
  participant A as Allocator
  E->>P: acquire allocator for message M
  P-->>E: allocator A
  E->>A: allocate all buffers for message M
  E->>Q: publish verified message and buffer release actions
  Q->>C: transfer message ownership
  C-->>A: Free each buffer on final release
```

## Cross-cutting concepts and decisions

### Pool contract reference
The authoritative pool lifetime and acquisition contract is defined in [AllocatorPool](#allocator-pool-contract-and-lifetime), and buffer release ownership is defined in [MessageBufferReleaser](#buffer-release-ownership).

### Release ownership decision
The authoritative rule for global and non-global allocator release ownership is defined in [MessageBufferReleaser](#buffer-release-ownership).

## Quality and risks

### Message-scoped allocation
Using a separate allocator per message makes buffer release independent of later message receipt and keeps multi-buffer messages on one allocator.

### Queue boundary
The inbound queue transfers completed message entries and does not allocate message buffers or own allocator-pool state.
