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

##### Dispatch relationships
`ContextState` drains inbound batches and asks `StreamRegistry` to route each complete view. The
registry owns per-call queues and reports whether a view was routed, discarded as delayed traffic,
or requires a protocol error or connection shutdown.

```mermaid
classDiagram
  class ContextState
  class BackgroundThreadInterface
  class StreamRegistry {
    +reserve_local_stream_id()
    +dispatch(InboundMessage)
    +take_call_message(stream_id)
    +take_control_message()
    +mark_local_close_accepted(stream_id)
  }
  class CallState {
    pending_messages
    local_close_accepted
    peer_close_received
  }
  class DispatchResult {
    Routed
    Discarded
    ProtocolError
    ConnectionShutdown
  }
  ContextState --> BackgroundThreadInterface : drains batches and waits
  ContextState *-- StreamRegistry
  StreamRegistry *-- "0..*" CallState
  StreamRegistry ..> DispatchResult : returns
```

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

## Implementation sketches
The sketches illustrate the decisions behind the preceding rules. Container types and error
helpers are conceptual; protocol ownership and ordering rules remain authoritative in the linked
protocol specification.

### Local ID reservation
The configured endpoint starts with its protocol-assigned local ID sequence and advances by two.
Reserving an ID advances the local high-water mark immediately, so abandoning its opening builder
does not make the ID reusable.

```text
reserve_local_stream_id():
    if next_local_stream_id is absent:
        return allocation_failure

    id = next_local_stream_id
    local_high_water_mark = id
    if id > UINT64_MAX - 2:
        next_local_stream_id = absent
    else:
        next_local_stream_id = id + 2
    return id
```

### Inbound dispatch
Stream `0` is reserved for control messages. For call messages, active streams accept non-opening
messages in FIFO order until peer close; inactive IDs are classified by endpoint ownership and
high-water marks.

```text
dispatch(view):
    if view is a control message:
        if view is null or view.stream_id != 0:
            return ProtocolError
        control_pending.push(view)
        return view.has_close_connection ? ConnectionShutdown : Routed

    if view is not a call message or view is null or view.stream_id == 0:
        return ProtocolError

    id = view.stream_id
    if active_calls contains id:
        state = active_calls[id]
        if state.peer_close_received:
            return Discarded
        if view.contains_open_call:
            return ProtocolError
        state.pending.push(view)
        if view.contains_close_call:
            state.peer_close_received = true
        return Routed

    if id belongs to the local endpoint:
        if view.contains_open_call or id > local_high_water_mark:
            return ProtocolError
        return Discarded  // delayed traffic for a retired local-owned ID

    if id <= peer_high_water_mark:
        return view.contains_open_call ? ProtocolError : Discarded
    if not view.contains_open_call:
        return ProtocolError

    peer_high_water_mark = id
    active_calls[id] = CallState(pending = [view],
                                 peer_close_received = view.contains_close_call)
    unaccepted_call_ids.push(id)
    return Routed
```

### Inbound batch handoff
The background component supplies complete messages; it does not inspect the registry or call handles.

```text
dispatch_inbound_batch():
    for view in background_thread.dequeue_inbound_messages():
        outcome = stream_registry.dispatch(view)
        if outcome == ProtocolError:
            publish_protocol_error_and_request_shutdown()
            return
        if outcome == ConnectionShutdown:
            publish_connection_shutdown_and_request_shutdown()
            return
```

### Outbound acceptance
The call state transition for a local close occurs only after the outbound queue accepts the
message. Rejection recovers the builder for the caller; earlier accepted messages remain ahead of
an accepted close in FIFO order.

Opening a call registers its reserved ID before enqueueing the opening message. If enqueue fails,
the registry entry is rolled back, but the ID and high-water mark remain consumed.

```text
open_call(opening_builder):
    if opening_builder is null or not owned_by_context(opening_builder):
        return InvalidArgument
    id = opening_builder.stream_id
    if not opening_builder.contains_open_call:
        return InvalidArgument
    if not stream_registry.register_local_call(id, opening_builder.contains_close_call):
        return InvalidArgument

    outbound = wrap(move(opening_builder))
    if not background_thread.enqueue_outbound_message(outbound):
        opening_builder = recover_opening_builder(move(outbound))
        stream_registry.rollback_local_call(id)
        return enqueue_failure
    return id
```

```text
send_call_message(stream_id, caller_builder):
    state = stream_registry.find_call_state(stream_id)
    if state is absent or state.peer_close_received:
        return PeerClosed
    if state.local_close_accepted:
        return ProtocolError
    if caller_builder is null or not owned_by_context(caller_builder):
        return InvalidArgument
    if caller_builder.stream_id != stream_id or caller_builder.contains_open_call:
        return InvalidArgument

    closes_call = caller_builder.contains_close_call
    outbound = wrap(move(caller_builder))
    if not background_thread.enqueue_outbound_message(outbound):
        caller_builder = recover_builder(move(outbound))
        return enqueue_failure
    if closes_call:
        stream_registry.mark_local_close_accepted(stream_id)
    return accepted
```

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
