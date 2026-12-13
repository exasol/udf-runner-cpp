# Context

## Context and goals

### Purpose
`Context` owns protocol state for one connection and gives its worker a connection-wide readiness API, call-scoped handles, and a stream-0 control handle.

### Scope
This component owns worker-visible message routing and logical stream state; socket I/O and cross-thread queues belong to [Background I/O](background_io.md#context-facing-interface), and protocol wire rules remain in the [low-level protocol](../protocol/low_level/protocol.md).

## Structure

### Context component relationships
`ContextImpl` holds shared state through `ContextStateInterface`, which `ContextState` implements. `ContextState` owns the `StreamRegistry` and background interface; call and control-stream handles retain only weak references to the state interface.

```mermaid
classDiagram
  class Context
  class Call
  class ControlStream
  class ContextImpl
  class CallImpl
  class ControlStreamImpl
  class ContextStateInterface {
    <<interface>>
  }
  class ContextState
  class StreamRegistry
  class CallState
  class BackgroundThreadInterface
  ContextImpl ..|> Context
  CallImpl ..|> Call
  ControlStreamImpl ..|> ControlStream
  ContextImpl o-- ContextStateInterface : shared state
  ContextState ..|> ContextStateInterface
  ContextImpl *-- ControlStreamImpl
  ContextState *-- StreamRegistry
  StreamRegistry *-- "0..*" CallState
  ContextState --> BackgroundThreadInterface
  ContextImpl ..> CallImpl : creates
  CallImpl ..> ContextStateInterface : weak reference
  ControlStreamImpl ..> ContextStateInterface : weak reference
```

### Logical stream state
Stream IDs, pending queues, inbound-call ordering, and dispatch are defined in the [StreamRegistry design](context_implementation.md#stream-state).

### Interface and implementation relationships
Worker-facing interfaces are backed by Internal implementations that retain verified frame storage and expose typed views; the [relationship diagram source](interface_implementation_relationships.mmd) is the source of truth for the [rendered implementation map](interface_implementation_relationships.svg).

### Design specifications
The [Context interface](context_interface.md) defines worker-facing handle operations; [Context messages](context_messages.md) defines message types and field semantics; the [Context implementation](context_implementation.md) defines internal state, stream routing, and lifecycle behavior.
