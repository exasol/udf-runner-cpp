# UDF Runner v2 Design

## Context and goals

### Purpose
The runner accepts protocol-v2 connections, schedules one worker invocation per connection, and provides a worker-facing context for protocol operations.

### Scope
This design defines runner-side component boundaries, interfaces, ownership, and behavior; the [protocol design](../README.md) remains authoritative for wire-level rules.

## Constraints and strategy

### API and Internal boundary
The `exasol::udf::v2::interface` namespace contains caller-facing contracts, while `exasol::udf::v2::internal` contains transport, scheduling, and protocol implementation details; the [layering diagram source](layered_architecture.mmd) and [rendered diagram](layered_architecture.svg) show this boundary.

### Protocol boundary
The runner validates and implements protocol rules without redefining them; protocol framing and call semantics are linked from the relevant component sections.

## Structure

### Runner components
The component diagram shows the runner's ownership and dependency flow; each component specification owns the details of its boundary and behavior, and the [Mermaid source](component_relationships.mmd) is the source of truth for the [rendered diagram](component_relationships.svg).

![Runner component relationships](component_relationships.svg)

### Component specifications
The component design and authoritative interface contracts are defined in the linked specifications.

- [Runner](runner.md#purpose)
- [ConnectionAcceptor](connection_acceptor.md#purpose)
- [Socket](socket.md#purpose)
- [Context](context.md#purpose)
- [Background I/O](background_io.md#purpose)
- [Allocator pool](allocator_pool.md#purpose)
- [Thread factory](thread_factory.md#purpose)
- [Linux epoll](epoll.md#purpose)
- [Arrow bridge](arrow_bridge.md#purpose)

## Interfaces

### Worker-facing API
Workers interact with `Context`, `Call`, and `ControlStream` through project-owned C++ types and exchange Arrow data through the Arrow C Data Interface; see the [Context API contract](context_interface.md#worker-facing-interface) and [message type contract](context_messages.md).

### Component interfaces
Components depend on their children through the interfaces documented in the linked component specifications, with ownership transfer stated at each handoff.

## Behavior

### Connection lifecycle
An accepted connection moves from the acceptor to a worker, then to a context that owns protocol state until close or failure; the [Mermaid source](connection_lifecycle.mmd) is the source of truth for the [rendered lifecycle sequence](connection_lifecycle.svg).

![Connection lifecycle](connection_lifecycle.svg)

### Context and transport behavior
Context owns worker-visible stream dispatch while background I/O owns socket processing; [Context readiness and stream consumption](context_interface.md#readiness-and-stream-consumption), [internal Context dispatch](context_implementation.md#readiness-and-stream-consumption), and [background read/write ordering](background_io.md#read-and-write-ordering) define their ordering and failure behavior.

### Descriptor ownership
An accepted connection has one owner through queue submission, worker execution, context creation, and teardown; the [ownership state diagram source](descriptor_ownership.mmd) and [rendered diagram](descriptor_ownership.svg) show those transitions.

## Cross-cutting concepts and decisions

### Ownership and dependency direction
Ownership transfers from the runner user through composition, acceptance, worker execution, and context creation, while dependencies point from the API boundary into Internal implementations.

### Source of protocol truth
The [low-level protocol](../protocol/low_level/protocol.md), [call lifecycle](../protocol/low_level/call_lifecycle.md), and [high-level calls](../protocol/high_level/calls.md) define wire and call semantics; runner specifications link to them instead of restating them as runner decisions.

## Quality and risks

### Failure containment
Each ownership handoff has a corresponding cleanup path, and the runner contains worker failures within the Internal implementation boundary.

### Design consistency
The component specifications are authoritative for component-specific contracts; cross-file links point to the concern heading that owns each contract or decision.
