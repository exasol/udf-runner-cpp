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
