# Context Interface

## Context and goals

### Purpose
The Context interface gives one worker connection-wide readiness, call-scoped handles, and access to connection-level control traffic.

### Scope
This specification defines the worker-facing `Context`, `Call`, and `ControlStream` contracts and observable operation behavior. The [Context message contract](context_messages.md) defines builder and view types and their field semantics; internal stream state is defined by the [Context implementation](context_implementation.md).

## Constraints and strategy

### Worker-facing boundary
Workers use project-owned C++ types and do not receive a socket, file descriptor, numeric stream selector, generated FlatBuffer type, or event-loop object.

### Single-owner operations
One worker thread owns a context and its handles; concurrent operations on one context, including receives on separate calls, are outside the contract.

## Structure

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

The complete declaration is shown in the [worker-facing interface](#worker-facing-interface).

#### Behavior

##### Peer and local call creation
`accept_call()` returns the next peer call with its opening message queued for the first receive. `create_opening_call_message_builder()` reserves a local ID and binds it to the returned builder; `open_call()` validates and registers that reserved ID, then submits one opening message as defined by the [composite call message contract](context_messages.md#composite-call-message), without waiting for a response.

##### Open-call ownership
A reserved local ID remains consumed if its builder is abandoned or opening fails; builder ownership follows the [message ownership contract](context_messages.md#message-composition-and-ownership).

#### Cross-cutting concepts and decisions

##### Result semantics
An absent timeout waits indefinitely, a zero timeout polls, and a finite timeout becomes one absolute deadline reused across all waits and retries.

#### Quality and risks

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

The complete declaration is shown in the [worker-facing interface](#worker-facing-interface).

#### Behavior

##### Peer close delivery
A message containing `close_call` remains behind earlier queued messages, is returned intact exactly once, and makes later receive operations return `PeerClosed`.

##### Local close acceptance
Accepting a send with `close_call` atomically queues it after earlier sends and seals the send side; later sends fail with `ProtocolError` while receive remains available for peer traffic.

##### Flow control and timeout
A send waits for required data credit using the operation's absolute deadline; timeout or rejection leaves builder ownership with the caller as defined by the [message ownership contract](context_messages.md#message-composition-and-ownership).

#### Cross-cutting concepts and decisions

##### Composite messages
Permitted call message fields and combinations are defined by the [composite call message contract](context_messages.md#composite-call-message).

#### Quality and risks

##### In-flight messages
A local close does not discard peer messages already in flight; after the peer close is dispatched, later messages for that stream are discarded.

### Class: ControlStream

#### Context and goals

##### Responsibility
`ControlStream` represents connection-level protocol traffic on stream `0`.

#### Constraints and strategy

##### Field separation
The [control message contract](context_messages.md#control-message) limits its builder and view to connection-level fields.

#### Structure

##### Context ownership
The control stream is owned by its Context, and the returned reference is valid only while that Context object exists.

#### Interfaces

The complete declaration is shown in the [worker-facing interface](#worker-facing-interface).

#### Behavior

##### Connection-close delivery
A received `close_connection` view is returned once after earlier control messages; once consumed, later control operations report `ContextClosed`.

#### Cross-cutting concepts and decisions

##### Send ownership
Builder and Arrow ownership for accepted or rejected sends is defined by the [message ownership contract](context_messages.md#message-composition-and-ownership).

#### Quality and risks

##### Control isolation
A control receive never returns call traffic, and call-only fields cannot be built or delivered through this stream.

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

Builder and view types, permitted fields, and Arrow ownership are defined in the [Context message contract](context_messages.md).

### Status and result contract
Readiness calls return `MessageStatus` without consuming a message, while consuming or sending calls return a `Result<T>` with an `OperationStatus` such as `Ok`, `TimedOut`, `Cancelled`, `PeerClosed`, `ProtocolError`, `TransportError`, `ContextClosed`, or `InvalidArgument`; `MessageStatus` distinguishes `MessageAvailable`, `NoMessage`, `TimedOut`, `Cancelled`, `PeerClosed`, `ConnectionError`, and `ContextClosed`.

Conceptually, a value-returning result contains a status, an optional value, and optional error
details; `Result<void>` omits the value:

```text
Result<T> {
    OperationStatus status
    optional<T> value
    optional<ErrorInfo> error
}

Result<void> {
    OperationStatus status
    optional<ErrorInfo> error
}
```

Success has status `Ok` and a value when `T` is not `void`. Failure has no value and may carry an
`ErrorInfo`. `ContextClosed` means the context is no longer available to the operation, including
when a handle outlives it; `PeerClosed` reports closure of one call stream.

## Behavior

### Readiness and stream consumption
`receive_status()` observes unread messages on any stream, `is_new_inbound_call_available()` observes the unaccepted-call queue, and `wait_for_message()` waits for global activity; none consumes a message, while each call or control receive consumes only its own pending sequence.

### Close and timeout behavior
A finite wait uses one steady-clock deadline and timeout leaves later messages available; no-argument call receive waits indefinitely, no-argument control receive polls, and peer `close_call` is delivered once after earlier call messages before subsequent receives report `PeerClosed`.

## Cross-cutting concepts and decisions

### Protocol authority
The [call lifecycle](../protocol/low_level/call_lifecycle.md), [high-level calls](../protocol/high_level/calls.md), [payload contract](../protocol/high_level/payloads.md), and [data-stream rules](../protocol/low_level/data_stream.md) define wire behavior; this component adds only runner-side validation and dispatch policy.

## Quality and risks

### Stream isolation
A call receive never returns another call's or control traffic, and a control receive never returns call traffic even when complete messages are interleaved on the connection.
