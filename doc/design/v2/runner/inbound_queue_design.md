# InboundMessageQueue Design

## Context and goals

### Scheduler-to-Context boundary
The [InboundMessageQueueInterface](#class-inboundmessagequeueinterface) defines the producer and consumer
boundary for verified messages and terminal outcomes.

### Terminal-result responsibility
The [terminal-result retention contract](#terminal-result-retention) defines how the first observed
terminal outcome is classified and retained for Context.

## Constraints and strategy

### Producer and consumer roles
The EventLoop scheduler is the sole producer and Context is the sole consumer; entries retain FIFO
order, and the scheduler stops publishing after a terminal outcome.

## Structure

### Queue data flow
The interface carries verified messages and terminal outcomes from the scheduler to Context, while
the implementation stages messages and retains the first observed terminal outcome.

![InboundMessageQueue structure](inbound_queue_structure.svg)

[Mermaid source](inbound_queue_structure.mmd)

### Class: InboundMessageQueueInterface

#### Context and goals

##### Queue boundary
`InboundMessageQueueInterface` isolates EventLoop from the concrete inbound queue while preserving
the existing queue operations and producer/consumer roles.

#### Constraints and strategy

##### SPSC access contract
Scheduler-only enqueue operations publish entries, while Context-only wait and drain operations
consume them; the interface exposes no queue storage or staging state.

#### Structure

##### Interface implementation relationship
`InboundMessageQueue` implements the interface, and EventLoop owns the implementation through the
interface pointer passed to its constructor.

```mermaid
classDiagram
    class InboundMessageQueueInterface {
        <<interface>>
        +enqueue(InboundMessage&) bool
        +enqueue(BackgroundThreadResult const&) bool
        +wait_until(deadline) BackgroundThreadResult
        +dequeue_available() InboundBatch
    }
    class InboundMessageQueue
    InboundMessageQueue ..|> InboundMessageQueueInterface
```

#### Interfaces

##### C++ contract
The interface exposes the producer operations and Context-facing wait and drain operations used by
`EventLoop` and `BackgroundThreadImpl`.

```cpp
class InboundMessageQueueInterface {
public:
    virtual ~InboundMessageQueueInterface() = default;

    virtual bool enqueue(InboundMessage& message) = 0;
    virtual bool enqueue(const BackgroundThreadResult& result) = 0;
    [[nodiscard]] virtual BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline) = 0;
    [[nodiscard]] virtual InboundBatch dequeue_available() = 0;
};
```

##### EventLoop ownership
`EventLoop` receives an owned `std::unique_ptr<InboundMessageQueueInterface>` and delegates
`wait_until()` and `dequeue_inbound_messages()` to it.

#### Behavior

##### Wait result classification
`wait_until()` returns `ShutdownRequested` when a terminal outcome has been observed, otherwise
`InboundAvailable` when messages are available, or `DeadlineExpired` when the deadline expires with
no entry available.

##### Message draining
`dequeue_available()` returns all staged and currently available verified messages in FIFO order;
terminal entries are consumed and retained internally rather than exposed in the protocol batch.

#### Cross-cutting concepts and decisions

##### Thread access
Only the implementation's blocking SPSC queue crosses threads; the scheduler enqueues entries, and
Context alone waits, drains, and accesses staged messages and the terminal-result latch.

#### Quality and risks

##### Enqueue ownership
Enqueueing a message transfers its contents only on success; a failed enqueue leaves the caller's
message unchanged.

### Class: InboundMessageQueue

#### Context and goals

##### Concrete queue implementation
`InboundMessageQueue` implements `InboundMessageQueueInterface` with the blocking SPSC queue used by
the v2 runner.

#### Constraints and strategy

##### Direct blocking queue
The implementation stores shared pointers to message-or-terminal variants in
`BlockingReaderWriterQueue` and does not use a separate waitable queue wrapper.

#### Structure

##### Queue and retained state
The queue owns the underlying SPSC storage, a Context-thread-only staged message batch, the first
terminal result, and a logging-provider reference used for duplicate terminal outcomes.

```mermaid
classDiagram
    class InboundMessageQueue {
        -BlockingReaderWriterQueue~QueueEntry~ queue_
        -InboundBatch staged_messages_
        -optional~BackgroundThreadResult~ terminal_result_
        +enqueue(InboundMessage&amp;) bool
        +enqueue(BackgroundThreadResult const&amp;) bool
        +wait_until(deadline) BackgroundThreadResult
        +dequeue_available() InboundBatch
    }
    class QueueEntry {
        <<shared_ptr>>
    }
    class EntryValue {
        <<variant>>
    }
    InboundMessageQueue *-- QueueEntry
    QueueEntry ..> EntryValue
```

#### Interfaces

##### Constructor and overrides
The implementation receives a `LoggingProviderIf` for duplicate-terminal warnings and overrides
each operation in `InboundMessageQueueInterface`.

```cpp
class InboundMessageQueue final : public InboundMessageQueueInterface {
public:
    explicit InboundMessageQueue(provider::logging::LoggingProviderIf& logging_provider);

    bool enqueue(InboundMessage& message) override;
    bool enqueue(const BackgroundThreadResult& result) override;
    [[nodiscard]] BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline) override;
    [[nodiscard]] InboundBatch dequeue_available() override;

private:
    using EntryValue = std::variant<InboundMessage, BackgroundThreadResult>;
    using QueueEntry = std::shared_ptr<EntryValue>;

    BlockingReaderWriterQueue<QueueEntry> queue_;
    provider::logging::LoggingProviderIf& logging_provider_;
    InboundBatch staged_messages_; // Context thread only.
    std::optional<BackgroundThreadResult> terminal_result_; // Context thread only.
};
```

#### Behavior

##### Terminal outcome validation
The terminal enqueue overload accepts only `ShutdownRequested`; the implementation asserts this
condition before publishing the entry.

##### Wait and collect
The consumer waits for one entry, observes it, and drains all immediately available entries; a
finite wait that reaches its deadline makes a final nonblocking dequeue attempt before returning
`DeadlineExpired`.

##### Terminal-result retention
The first observed terminal result is removed from the queue and latched; later waits return it even
when more messages are staged, while those messages remain available to `dequeue_available()`.

##### Duplicate terminal outcomes
Additional terminal outcomes are consumed, logged as warnings, and ignored; the first result remains
authoritative.

#### Cross-cutting concepts and decisions

##### Queue ordering
FIFO ordering ensures all entries published before a terminal result are observed first; observing
the terminal result takes precedence in `wait_until()` but does not discard already staged messages.

#### Quality and risks

##### Timed wait precision
Timed waits use the remaining steady-clock duration, rounded to microseconds with a one-microsecond
minimum for positive sub-microsecond intervals, and retry until the deadline or an entry arrives.

## Interfaces

### Context-facing result contract
`BackgroundThreadImpl` forwards Context-facing calls through `EventLoop`, which delegates waiting
and draining through the same [queue interface](#class-inboundmessagequeueinterface) used by direct
thread-pool access.

## Behavior

### Terminal and message order
The [wait result classification](#wait-result-classification), [message draining](#message-draining),
and [terminal-result retention](#terminal-result-retention) concerns define the ordering seen by
Context.

## Cross-cutting concepts and decisions

### Queue implementation boundary
Higher-level EventLoop designs depend on `InboundMessageQueueInterface`; the concrete
`InboundMessageQueue` owns its queue storage, staging, terminal-result classification, and logging.

## Quality and risks

### Queue completion contract
The scheduler publishes the terminal entry after all valid messages and then stops publishing,
ensuring Context observes the terminal result only after earlier entries.
