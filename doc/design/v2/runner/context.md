# Context

## Context and goals

### Purpose
`Context` owns protocol state for one connection and gives its worker a connection-wide readiness API, call-scoped handles, and a stream-0 control handle.

### Scope
This component owns worker-visible message routing and logical stream state; socket I/O and cross-thread queues belong to [Background I/O](background_io.md#context-facing-interface), and protocol wire rules remain in the [low-level protocol](../protocol/low_level/protocol.md).

## Constraints and strategy

### Worker-facing boundary
Workers use `Context`, `Call`, and `ControlStream` without receiving a socket, file descriptor, numeric stream selector, generated FlatBuffer type, or event-loop object.

### Endpoint-role configuration
`ContextManager` supplies a required immutable `EndpointRole` to each context; production accepted connections use `Server`, while tests may construct either role to check allocation and peer ownership.

### Single-owner operations
One worker thread owns a context and its handles, and concurrent operations on one context—including receives on separate calls—are outside the contract.

## Structure

### Context component relationships
`ContextImpl` owns a shared `ContextState`; that state owns the `StreamRegistry` and background interface, while call handles retain only weak references to the state.

```mermaid
classDiagram
  class Context
  class Call
  class ControlStream
  class ContextImpl
  class ContextState
  class StreamRegistry
  class CallState
  class BackgroundThreadInterface
  ContextImpl ..|> Context
  ContextImpl *-- ContextState
  ContextImpl *-- ControlStream
  ContextState *-- StreamRegistry
  StreamRegistry *-- "0..*" CallState
  ContextState --> BackgroundThreadInterface
  ContextState ..> Call : creates handle
```

### Logical stream state
`StreamRegistry` owns stream IDs, per-stream pending messages, the unaccepted-call order, and the control queue; Background I/O moves complete messages but does not inspect or mutate registry state.

### Interface and implementation relationships
Worker-facing interfaces are backed by Internal implementations that retain verified frame storage and expose typed views; the [relationship diagram source](interface_implementation_relationships.mmd) is the source of truth for the [rendered implementation map](interface_implementation_relationships.svg).

### Class: Context

#### Context and goals

##### Responsibility
`Context` provides connection-wide readiness, peer-call acceptance, local-call opening, and access to the connection control stream.

#### Constraints and strategy

##### Stream selection
The worker selects traffic through a handle rather than passing a stream ID, leaving allocation and routing private to the context.

#### Structure

##### Handle relationships
`Context` owns the connection-scoped `ControlStream` and creates `Call` handles bound to individual logical streams.

```mermaid
classDiagram
  class Context
  class Call
  class ControlStream
  Context ..> Call : accepts or opens
  Context *-- ControlStream : stream 0
```

#### Interfaces

##### C++ contract
`Context` exposes global readiness and call lifecycle operations without exposing transport state.

```cpp
#include <chrono>
#include <optional>

class Context {
public:
    virtual MessageStatus receive_status() const = 0;
    virtual bool is_new_inbound_call_available() const = 0;
    virtual MessageStatus wait_for_message() = 0;
    virtual MessageStatus wait_for_message(Timeout timeout) = 0;
    virtual Result<std::unique_ptr<Call>> accept_call() = 0;
    virtual std::unique_ptr<OpeningCallMessageBuilder>
        create_opening_call_message_builder() = 0;
    virtual Result<std::unique_ptr<Call>>
        open_call(std::unique_ptr<OpeningCallMessageBuilder>&& message) = 0;
    virtual ControlStream& control_stream() = 0;
};
```

#### Behavior

##### Peer and local call creation
`accept_call()` removes the next inbound call from the unaccepted-call order; `open_call()` reserves a local ID, registers state, and accepts its opening message without waiting for a response.

##### Open-call ownership
A reserved local ID remains consumed if its builder is abandoned or opening fails, and builder ownership transfers only after the context accepts the opening message.

#### Cross-cutting concepts and decisions

##### Result semantics
An absent timeout waits indefinitely, a zero timeout polls, and a finite timeout becomes one absolute deadline reused across all waits and retries.

#### Quality and risks

##### Startup publication
The context is visible to the worker only after Background I/O startup succeeds; failed construction reclaims the connection and publishes no partially usable handle.

### Class: Call

#### Context and goals

##### Responsibility
`Call` represents one logical call stream and exposes only messages and sends bound to that stream.

#### Constraints and strategy

##### Opening-message visibility
The first successful receive on a peer-opened call returns its complete opening message; a locally opened call's first receive returns the peer's first response.

#### Structure

##### Stream binding
A call handle stores its logical stream identity and delegates operations to context-owned state rather than owning the connection or pending queue.

#### Interfaces

##### C++ contract
`Call` provides non-consuming readiness, timed receive, and ownership-aware send for one stream.

```cpp
class Call {
public:
    virtual MessageStatus receive_status() const = 0;
    virtual std::unique_ptr<CallMessageBuilder> create_message_builder() const = 0;
    virtual Result<std::unique_ptr<CallMessageView>> receive() = 0;
    virtual Result<std::unique_ptr<CallMessageView>> receive(Timeout timeout) = 0;
    virtual Result<void> send(std::unique_ptr<CallMessageBuilder>&& message) = 0;
    virtual Result<void> send(
        std::unique_ptr<CallMessageBuilder>&& message, Timeout timeout) = 0;
};
```

#### Behavior

##### Peer close delivery
A message containing `close_call` remains behind earlier queued messages, is returned intact exactly once, and makes later receive operations return `PeerClosed`.

##### Local close acceptance
Accepting a send with `close_call` atomically queues it after earlier sends and seals the send side; later sends fail with `ProtocolError` while receive remains available for peer traffic.

##### Flow control and timeout
A send waits for required data credit using the operation's absolute deadline; timeout or rejection retains the builder and its Arrow owners.

#### Cross-cutting concepts and decisions

##### Composite messages
A call builder can combine open, payload, schema, reset, record-batch, error, and close fields where the protocol permits; `open_call` is confined to the opening message.

#### Quality and risks

##### In-flight messages
A local close does not discard peer messages already in flight; after the peer close is dispatched, later messages for that stream are discarded.

### Class: ControlStream

#### Context and goals

##### Responsibility
`ControlStream` represents connection-level protocol traffic on stream `0`.

#### Constraints and strategy

##### Field separation
Its builder and view expose only connection-level capabilities, keepalive, payload, error, and close fields.

#### Structure

##### Context ownership
The control stream is owned by its Context, and the returned reference is valid only while that Context object exists.

#### Interfaces

##### C++ contract
`ControlStream` exposes stream-local readiness, receive, and send without a numeric stream selector.

```cpp
class ControlStream {
public:
    virtual MessageStatus receive_status() const = 0;
    virtual std::unique_ptr<ControlMessageBuilder> create_message_builder() const = 0;
    virtual Result<std::unique_ptr<ControlMessageView>> receive() = 0;
    virtual Result<std::unique_ptr<ControlMessageView>> receive(Timeout timeout) = 0;
    virtual Result<void> send(std::unique_ptr<ControlMessageBuilder>&& message) = 0;
};
```

#### Behavior

##### Connection-close delivery
A received `close_connection` view is returned once after earlier control messages; once consumed, later control operations report `ContextClosed`.

#### Cross-cutting concepts and decisions

##### Send ownership
A rejected send retains its builder with the caller, and an accepted send transfers it to the context's outbound path.

#### Quality and risks

##### Control isolation
A control receive never returns call traffic, and call-only fields cannot be built or delivered through this stream.

### Class: ContextState

#### Context and goals

##### Responsibility
`ContextState` is the connection lifetime anchor for logical stream state, background operations, and the first terminal cause.

#### Constraints and strategy

##### Weak handle lifetime
`ContextImpl` owns the state strongly while `Call` handles use weak references, so handles can safely outlive the connection without retaining it.

#### Structure

##### Owned state
`ContextState` owns `StreamRegistry`, `BackgroundThreadInterface`, the lifecycle state, and terminal diagnostics.

```mermaid
classDiagram
  class ContextState
  class StreamRegistry
  class BackgroundThreadInterface
  class ContextLifecycle
  ContextState *-- StreamRegistry
  ContextState *-- BackgroundThreadInterface
  ContextState *-- ContextLifecycle
```

#### Interfaces

##### Internal operations
The state resolves stream handles, validates worker operations, dispatches inbound batches, and delegates accepted messages and shutdown to Background I/O.

#### Behavior

##### Receive and dispatch
A receive checks its selected pending queue, drains and routes available complete messages, then waits only when that queue remains empty.

##### Terminal transition
The state transitions one way from `Active` to a closing or failed state and then `Closed`; the first terminal cause remains the result returned to workers.

##### Context destruction
Destruction requests bounded Background I/O shutdown, releases pending views, and closes state; an already latched transport failure skips a close exchange and remains available for diagnostics.

#### Cross-cutting concepts and decisions

##### Queue boundary
The state is the sole consumer of inbound batches and sole producer of outbound batches at the worker boundary; Background I/O never calls worker code or touches stream registry state.

#### Quality and risks

##### Serialized access
All state and registry operations run on the context's owning worker thread, avoiding concurrent mutation of per-stream pending sequences.

### Class: StreamRegistry

#### Context and goals

##### Responsibility
`StreamRegistry` tracks the control stream, live call streams, unaccepted calls, pending messages, and stream-ID high-water state for one context.

#### Constraints and strategy

##### Protocol ownership rules
The registry applies the endpoint ownership and ID-reuse rules from the protocol's [Stream Ownership section](../protocol/low_level/protocol.md#stream-ownership) without defining a second wire-level rule set.

#### Structure

##### Stream state
The registry stores one `CallState` per live call and per-stream FIFO queues, plus the ordered unaccepted-call IDs and control pending sequence.

#### Interfaces

##### Internal registry operations
The registry reserves local IDs, accepts peer openings, routes complete views, takes pending messages, and retires calls after terminal delivery.

#### Behavior

##### Inbound dispatch
The registry first validates view kind and stream ID, routes stream `0` to control, routes active call traffic in FIFO order, admits only a valid peer opening on a new peer-owned ID, discards delayed traffic for retired IDs, and reports other invalid combinations as protocol errors.

##### Stream close ordering
A peer close view is queued after earlier messages and marks the peer side closed; subsequent messages for that call are discarded, and the call state is removed only after the terminal view is consumed.

##### Outbound allocation
Local IDs advance by the configured endpoint's sequence and are never reused; local close seals sends but retains stream state for inbound messages until peer close or connection termination.

#### Cross-cutting concepts and decisions

##### Stream identity
Each message view carries its verified `stream_id`; outbound builders are bound to an ID by their creating context handle, so queue metadata does not duplicate that identity.

#### Quality and risks

##### Invalid stream handling
Control/call view mismatches, openings on local-owned IDs, reused peer IDs, and unexplained IDs beyond the relevant high-water mark fail the connection as protocol errors.
### Subcomponent: Message builders and views

#### Context and goals

##### Responsibility
Message builders construct one composite call or control message, and typed views expose validated fields without exposing generated FlatBuffer types.

#### Constraints and strategy

##### Call and control separation
Opening and ordinary call builders share call fields, while the control builder has a separate connection-level field set that cannot contain call-only fields.

#### Structure

##### Builder and view relationships
Opening and ordinary call builders share a base, and specialized message views retain the verified frame storage plus any Arrow ownership they expose.

```mermaid
classDiagram
  class CallMessageBuilderBase
  class OpeningCallMessageBuilder
  class CallMessageBuilder
  class ControlMessageBuilder
  class CallMessageView
  class ControlMessageView
  class DataSchemaView
  class RecordBatchView
  CallMessageBuilderBase <|-- OpeningCallMessageBuilder
  CallMessageBuilderBase <|-- CallMessageBuilder
  CallMessageView *-- DataSchemaView
  CallMessageView *-- RecordBatchView
```

#### Interfaces

##### C++ field contract
The builders provide only the operations needed to construct permitted fields, and data views make Arrow ownership transfer explicit.

```cpp
class CallMessageBuilderBase {
public:
    virtual CallMessageBuilderBase& add_payload(
        std::string_view name, std::string_view value, bool binary) = 0;
    virtual CallMessageBuilderBase& data_schema(
        ArrowSchemaPtr schema, bool has_group_id, bool has_row_id) = 0;
    virtual CallMessageBuilderBase& reset(std::uint64_t row_id) = 0;
    virtual CallMessageBuilderBase& record_batch(
        ArrowArrayWrapper array, bool is_end_of_group) = 0;
    virtual CallMessageBuilderBase& error(std::string_view code, std::string_view text) = 0;
    virtual CallMessageBuilderBase& close_call() = 0;
};

class OpeningCallMessageBuilder : public CallMessageBuilderBase {
public:
    virtual OpeningCallMessageBuilder& open_call(std::string_view name) = 0;
};

class DataSchemaView {
public:
    virtual ArrowSchemaPtr take_schema() && = 0;
    virtual bool has_group_id() const noexcept = 0;
    virtual bool has_row_id() const noexcept = 0;
};

class RecordBatchView {
public:
    virtual ArrowArrayWrapper take_array() && = 0;
    virtual bool is_end_of_group() const noexcept = 0;
};
```

#### Behavior

##### Composite call message
A call message may contain payloads, `DataSchema`, `Reset`, `RecordBatch`, `error`, and `close_call` in any protocol-permitted combination; `open_call` appears only in the first outbound message or the first inbound message.

##### Data schema and record batch
Each data direction announces one schema before or with its first batch, the schema flags describe the reserved group-ID and row-ID prefix, and later batches reuse those flags; `is_end_of_group` marks only the final group in a non-empty batch.

##### Reset and flow-control metadata
`Reset(row_id)` requests a seek for batches not already in flight; `next_send_budget_in_bytes` remains internal flow-control state and is not set by the worker-facing builder.

##### Control message
A control message may contain capabilities, keepalive, payloads, error, and `close_connection`; a received connection-close view is delivered once after earlier control messages.

##### Typed view lifetime
Every view and wrapper retains verified immutable storage, and a second Arrow extraction returns an empty owner after the first rvalue-qualified `take_schema()` or `take_array()` transfer.

#### Cross-cutting concepts and decisions

##### Arrow C Data ownership
The context boundary carries `ArrowSchemaPtr` and `ArrowArrayWrapper` through the Arrow C Data Interface, with optional import defined by the [Arrow bridge](arrow_bridge.md#arrow-conversion-ownership) and allocator lifetime defined by the [allocator pool](allocator_pool.md#allocator-pool-contract-and-lifetime).

##### Validation authority
The context verifies each FlatBuffer frame before creating typed views and validates builder ownership, field combinations, schema ordering, correlation flags, group markers, and close ordering against the protocol documents.

#### Quality and risks

##### Single release
Each received Arrow object and verified frame lease has one owner at a time and is released exactly once, including when a send is rejected or shutdown discards a pending view.

## Interfaces

### Worker-facing interface
The interface namespace provides connection-wide status and waits, inbound-call readiness and acceptance, outbound-call opening, per-call receive/send, and stream-0 control operations through project-owned C++ types.

```cpp
#include <chrono>
#include <optional>

namespace exasol::udf::v2::interface {

using Timeout = std::optional<std::chrono::steady_clock::duration>;

class Context {
public:
    virtual MessageStatus receive_status() const = 0;
    virtual bool is_new_inbound_call_available() const = 0;
    virtual MessageStatus wait_for_message() = 0;
    virtual MessageStatus wait_for_message(Timeout timeout) = 0;
    virtual Result<std::unique_ptr<Call>> accept_call() = 0;
    virtual std::unique_ptr<OpeningCallMessageBuilder>
        create_opening_call_message_builder() = 0;
    virtual Result<std::unique_ptr<Call>>
        open_call(std::unique_ptr<OpeningCallMessageBuilder>&& message) = 0;
    virtual ControlStream& control_stream() = 0;
};

class Call {
public:
    virtual MessageStatus receive_status() const = 0;
    virtual std::unique_ptr<CallMessageBuilder> create_message_builder() const = 0;
    virtual Result<std::unique_ptr<CallMessageView>> receive() = 0;
    virtual Result<std::unique_ptr<CallMessageView>> receive(Timeout timeout) = 0;
    virtual Result<void> send(std::unique_ptr<CallMessageBuilder>&& message) = 0;
    virtual Result<void> send(
        std::unique_ptr<CallMessageBuilder>&& message, Timeout timeout) = 0;
};

class ControlStream {
public:
    virtual MessageStatus receive_status() const = 0;
    virtual std::unique_ptr<ControlMessageBuilder> create_message_builder() const = 0;
    virtual Result<std::unique_ptr<ControlMessageView>> receive() = 0;
    virtual Result<std::unique_ptr<ControlMessageView>> receive(Timeout timeout) = 0;
    virtual Result<void> send(std::unique_ptr<ControlMessageBuilder>&& message) = 0;
};

} // namespace exasol::udf::v2::interface
```

### Status and result contract
Readiness calls return `MessageStatus` without consuming a message, while consuming or sending calls return a `Result<T>` with an `OperationStatus` such as `Ok`, `TimedOut`, `Cancelled`, `PeerClosed`, `ProtocolError`, `TransportError`, `ContextClosed`, or `InvalidArgument`; `MessageStatus` distinguishes `MessageAvailable`, `NoMessage`, `TimedOut`, `Cancelled`, `PeerClosed`, `ConnectionError`, and `ContextClosed`.

### Child contracts
Context delegates accepted outbound messages, inbound availability, terminal results, and shutdown to the [Background I/O interface](background_io.md#context-facing-interface), and uses the allocator pool's [buffer-release ownership contract](allocator_pool.md#buffer-release-ownership) for received storage.

## Behavior

### Readiness and stream consumption
`receive_status()` observes unread messages on any stream, `is_new_inbound_call_available()` observes the unaccepted-call queue, and `wait_for_message()` waits for global activity; none consumes a message, while each call or control receive consumes only its own pending sequence.

```mermaid
sequenceDiagram
  participant W as Worker
  participant C as ContextState
  participant R as StreamRegistry
  participant B as Background I/O
  W->>C: receive on selected handle
  C->>R: inspect selected pending sequence
  alt message already pending
    R-->>C: next message
  else no selected message
    C->>B: wait for inbound availability or deadline
    B-->>C: inbound batch or terminal result
    C->>R: dispatch complete messages by stream_id
    R-->>C: selected message or no message
  end
  C-->>W: message, timeout, or terminal result
```

### Call opening
`accept_call()` waits for and returns the next peer-opened call with its complete opening message buffered for the first successful receive; `open_call()` sends one locally opened composite message and returns without waiting for a peer response.

### Close and timeout behavior
A finite wait uses one steady-clock deadline and timeout leaves later messages available; no-argument call receive waits indefinitely, no-argument control receive polls, and peer `close_call` is delivered once after earlier call messages before subsequent receives report `PeerClosed`.

### Context creation
`ContextManager::create()` constructs the context with a connected `Connection` and an explicit role, and publishes it only after its Background I/O implementation is ready.

## Cross-cutting concepts and decisions

### Message composition and ownership
Call messages may combine any protocol-permitted fields, while control messages contain only connection-level fields; accepted sends transfer builder and Arrow ownership, rejected sends retain it with the caller, and views retain verified storage for their documented lifetime.

### Arrow boundary
Schemas and arrays cross the core API through the Arrow C Data Interface; the [Arrow bridge conversion contract](arrow_bridge.md#arrow-conversion-ownership) owns optional Arrow C++ conversion and its ownership rules.

### Protocol authority
The [call lifecycle](../protocol/low_level/call_lifecycle.md), [high-level calls](../protocol/high_level/calls.md), [payload contract](../protocol/high_level/payloads.md), and [data-stream rules](../protocol/low_level/data_stream.md) define wire behavior; this component adds only runner-side validation and dispatch policy.

## Quality and risks

### Failure and cleanup
The context records the first terminal cause, rejects later operations, releases undelivered views, and does not let a `Call` handle keep the connection alive after context destruction.

### Stream isolation
A call receive never returns another call's or control traffic, and a control receive never returns call traffic even when complete messages are interleaved on the connection.
