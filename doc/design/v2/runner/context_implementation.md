# Context Implementation

## Context and goals

### Purpose
The implementation owns connection-scoped protocol state, dispatches complete messages to logical streams, and coordinates worker operations with Background I/O.

### Scope
This specification defines the internal `ContextState` and `StreamRegistry` responsibilities, their routing and lifecycle behavior, and context construction. The [Context interface](context_interface.md) is authoritative for worker-visible contracts.

## Constraints and strategy

### Endpoint-role configuration
`ContextManager` supplies an immutable `EndpointRole` to each context. Production accepted connections use `Server`; tests may construct either role to check allocation and peer ownership.

## Structure

### Component relationships
The [Context component relationships](context.md#context-component-relationships) show how `ContextImpl`, `ContextState`, `StreamRegistry`, and Background I/O are connected.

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

## Interfaces

### Background I/O dependency
Context delegates accepted outbound messages, inbound availability, terminal results, and shutdown to the [Background I/O interface](background_io.md#context-facing-interface).

### Worker-facing interface dependency
The implementation satisfies the [worker-facing Context interface](context_interface.md#worker-facing-interface) while keeping stream IDs and internal state private.

## Behavior

### Readiness and stream consumption
When a selected queue is empty, `ContextState` waits through Background I/O, dispatches complete inbound messages by `stream_id`, and checks the selected queue again.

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

### Context creation
`ContextManager::create()` constructs the context with a connected `Connection` and an explicit role, and publishes it only after its Background I/O implementation is ready.

