# Context Messages

## Context and goals

### Purpose
Message builders construct one composite call or control message, and typed views expose validated fields without exposing generated FlatBuffer types.

### Scope
This specification defines worker-facing call and control message builders, typed views, permitted fields, and message ownership. The [Context interface](context_interface.md) defines how workers submit and receive those messages; protocol wire rules remain in the [low-level protocol](../protocol/low_level/protocol.md).

## Constraints and strategy

### Call and control separation
Opening and ordinary call builders share call fields, while the control builder has a separate connection-level field set that cannot contain call-only fields.

## Structure

### Builder and view relationships
Opening and ordinary call builders share a base, and specialized message views retain the verified frame storage plus any Arrow ownership they expose.

```mermaid
classDiagram
  class Context
  class Call
  class ControlStream
  class CallMessageBuilderBase
  class OpeningCallMessageBuilder
  class CallMessageBuilder
  class ControlMessageBuilder
  class CallMessageView
  class ControlMessageView
  class OpenCallView
  class PayloadsView
  class PayloadView
  class PayloadValueView
  class DataSchemaView
  class ResetView
  class RecordBatchView
  class ErrorView
  class CloseCallView
  class ServerCapabilitiesView
  class VersionView
  class KeepAliveView
  class CloseConnectionView
  Context ..> OpeningCallMessageBuilder : creates
  Context ..> Call : accepts or opens
  Context --> ControlStream : returns stream 0
  Call ..> CallMessageBuilder : creates and sends
  Call --> CallMessageView : receives
  ControlStream ..> ControlMessageBuilder : creates and sends
  ControlStream --> ControlMessageView : receives
  CallMessageBuilderBase <|-- OpeningCallMessageBuilder
  CallMessageBuilderBase <|-- CallMessageBuilder
  CallMessageView ..> OpenCallView : exposes
  CallMessageView ..> PayloadsView : exposes
  CallMessageView ..> DataSchemaView : exposes
  CallMessageView ..> ResetView : exposes
  CallMessageView ..> RecordBatchView : exposes
  CallMessageView ..> ErrorView : exposes
  CallMessageView ..> CloseCallView : exposes
  ControlMessageView ..> ServerCapabilitiesView : exposes
  ControlMessageView ..> KeepAliveView : exposes
  ControlMessageView ..> PayloadsView : exposes
  ControlMessageView ..> ErrorView : exposes
  ControlMessageView ..> CloseConnectionView : exposes
  PayloadsView ..> PayloadView : exposes items
  PayloadView ..> PayloadValueView : exposes value
  ServerCapabilitiesView ..> VersionView : exposes version
```

## Interfaces

### C++ field contract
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

class CallMessageBuilder : public CallMessageBuilderBase {};

class ControlMessageBuilder {
public:
    virtual ControlMessageBuilder& server_capabilities(
        std::uint32_t major, std::uint32_t minor, std::endian endianness,
        std::uint32_t number_of_supported_workers) = 0;
    virtual ControlMessageBuilder& keep_alive() = 0;
    virtual ControlMessageBuilder& add_payload(
        std::string_view name, std::string_view value, bool binary) = 0;
    virtual ControlMessageBuilder& error(std::string_view code, std::string_view text) = 0;
    virtual ControlMessageBuilder& close_connection() = 0;
};

class CallMessageView {
public:
    virtual std::uint64_t stream_id() const noexcept = 0;
    virtual std::unique_ptr<OpenCallView> open_call() const = 0;
    virtual std::unique_ptr<PayloadsView> payloads() const = 0;
    virtual std::unique_ptr<DataSchemaView> data_schema() noexcept = 0;
    virtual std::unique_ptr<ResetView> reset() const = 0;
    virtual std::unique_ptr<RecordBatchView> record_batch() noexcept = 0;
    virtual std::unique_ptr<ErrorView> error() const = 0;
    virtual std::unique_ptr<CloseCallView> close_call() const = 0;
};

class ControlMessageView {
public:
    virtual std::uint64_t stream_id() const noexcept = 0;
    virtual std::unique_ptr<ServerCapabilitiesView> server_capabilities() const = 0;
    virtual std::unique_ptr<KeepAliveView> keep_alive() const = 0;
    virtual std::unique_ptr<PayloadsView> payloads() const = 0;
    virtual std::unique_ptr<ErrorView> error() const = 0;
    virtual std::unique_ptr<CloseConnectionView> close_connection() const = 0;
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

The sketches omit constructor, destructor, deleted copy/move, namespace, and include boilerplate;
they show the worker-facing method surface.

Repeated `add_payload()` calls append payloads in order. `data_schema()`, `record_batch()`, and
`error()` add or replace their corresponding singular field. The two-argument payload overload
defaults to a string payload; schema flags and `is_end_of_group` default to false in their
convenience overloads. The control builder has the same two-argument payload convenience overload.

The child views expose semantic values without exposing generated FlatBuffer types:

```text
OpenCallView { call_name() -> optional<string_view> }
PayloadsView { size() -> size_t; at(index) -> unique_ptr<PayloadView> }
PayloadView { name() -> optional<string_view>; value() -> unique_ptr<PayloadValueView> }
PayloadValueView {
    type() -> PayloadType
    string_value() -> optional<string_view>
    binary_value() -> optional<span<const uint8_t>>
}
ResetView { row_id() -> uint64 }
ErrorView { code() -> optional<string_view>; message() -> optional<string_view> }
CloseCallView { }
VersionView { major() -> uint32; minor() -> uint32 }
ServerCapabilitiesView {
    supported_version() -> unique_ptr<VersionView>
    endianness() -> Endianness
    number_of_supported_workers() -> uint32
}
KeepAliveView { }
CloseConnectionView { }
```

`PayloadType` distinguishes `String` and `Binary`; requesting a value through the wrong
representation returns an empty optional, and an out-of-range payload index returns `nullptr`.
`Endianness` has `Little` and `Big` values. Field accessors return `nullptr` when the field is
absent.

## Behavior

### Composite call message
A call message may contain payloads, `DataSchema`, `Reset`, `RecordBatch`, `error`, and `close_call` in any protocol-permitted combination; `open_call` appears only in the first outbound message or the first inbound message.

### Data schema and record batch
Each data direction announces one schema before or with its first batch, the schema flags describe the reserved group-ID and row-ID prefix, and later batches reuse those flags; `is_end_of_group` marks only the final group in a non-empty batch.

### Reset and flow-control metadata
`Reset(row_id)` requests a seek for batches not already in flight; `next_send_budget_in_bytes` remains internal flow-control state and is not set by the worker-facing builder.

### Control message
A control message may contain capabilities, keepalive, payloads, error, and `close_connection`; delivery ordering is defined by the [ControlStream contract](context_interface.md#connection-close-delivery).

### Typed view lifetime
Every view and wrapper retains verified immutable storage, and a second Arrow extraction returns an empty owner after the first rvalue-qualified `take_schema()` or `take_array()` transfer.

### Worked message examples

- **Composite opening:** A peer combines `open_call`, payloads, `DataSchema`, and its first
  `RecordBatch`. `accept_call()` returns the call, and its first receive returns all four fields in
  one view.
- **Outbound call:** The worker creates an opening builder, adds `open_call` and opening payloads,
  and passes it to `open_call()`. The returned `Call` receives the peer's response; it does not
  return the already-sent opening message.
- **Opening with close:** A peer combines `open_call` and `close_call`. The call is still accepted,
  and its first receive returns that complete opening-and-close view once.
- **Separate messages:** A peer sends `DataSchema`, `Reset`, and `RecordBatch` in three messages. The worker receives three successive views.
- **Error-only message:** An error without `close_call` is diagnostic and leaves the call open.
- **Close with final data:** A call message may combine a final batch, payloads, an error, and
  `close_call`, subject to protocol rules.
- **Control during call receive:** If `KeepAlive` arrives while `Call::receive()` waits, Context
  routes it to `ControlStream`; the call receive continues waiting for its own message or a
  terminal result.

## Cross-cutting concepts and decisions

### Message composition and ownership
Call messages may combine any protocol-permitted fields, while control messages contain only connection-level fields; accepted sends transfer builder and Arrow ownership, rejected sends retain it with the caller, and views retain verified storage for their documented lifetime.

### Arrow C Data ownership
The context boundary carries `ArrowSchemaPtr` and `ArrowArrayWrapper` through the Arrow C Data Interface, with optional import defined by the [Arrow bridge](arrow_bridge.md#arrow-conversion-ownership) and allocator lifetime defined by the [allocator pool](allocator_pool.md#allocator-pool-contract-and-lifetime).

### Validation authority
The context verifies each FlatBuffer frame before creating typed views and validates builder ownership, field combinations, schema ordering, correlation flags, group markers, and close ordering against the protocol documents.

## Quality and risks

### Single release
Each received Arrow object and verified frame lease has one owner at a time and is released exactly once, including when a send is rejected or shutdown discards a pending view.
