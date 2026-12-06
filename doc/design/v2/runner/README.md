# UDF Runner v2 Design

This directory describes the runner-side architecture for protocol v2. It is a design document set; it does not
define an implementation or commit to a concrete C++ class layout.

The runner is organized into two source-level namespaces:

1. The API namespace contains the caller-facing C++ contracts.
2. The Internal namespace owns sockets, accepting, worker scheduling, protocol contexts, and implementation
   dependencies.

`Runner` is the composition root for those components. A runner user transfers a `WorkerFactory` to a production
factory, which constructs `Runner` and its remaining owned components. Unit tests use the same construction seam with
owned test doubles.

The API namespace must not expose third-party symbols from the Internal namespace. A dependency may cross this
boundary only when it is vendored into an owned project namespace or uses a well-known interoperable ABI, such as the
Arrow C Data Interface.

## Documents

- [architecture.md](architecture.md) defines the namespace boundary and component responsibilities.
- [lifecycle.md](lifecycle.md) defines connection, worker, context, and shutdown lifecycles.
- [context_interface.md](context_interface.md) defines the worker-facing low-level context, call, and control-stream
  contract.
- [context_implementation.md](context_implementation.md) defines Context state, stream dispatch, and worker-visible
  send, receive, and close behavior.
- [background_thread_design.md](background_thread_design.md) defines the event loop, its waitable descriptors, and
  the initial dedicated-thread implementation of `BackgroundThreadInterface`.
- [background_thread_event_loop_interaction.md](background_thread_event_loop_interaction.md) traces how
  `BackgroundThreadImpl` schedules and delegates work to `EventLoop`.
- [waitable_blocking_queue_design.md](waitable_blocking_queue_design.md) defines the blocking inbound queue wrapper and
  its wait-and-drain contract.
- [inbound_queue_design.md](inbound_queue_design.md) defines inbound message draining, terminal-result handling, and
  producer/consumer ownership.
- [event_loop_design_overview.md](event_loop/event_loop_design_overview.md) specifies shared EventLoop components, readiness,
  and dispatch ordering.
- [event_loop_write_path_design.md](event_loop/event_loop_write_path_design.md) specifies outbound admission, sender coordination,
  encoding, and transmission.
- [event_loop_outbound_selector_design.md](event_loop/event_loop_outbound_selector_design.md) specifies the concrete outbound
  selector, its scheduling rules, and per-call state.
- [event_loop_read_path_design.md](event_loop/event_loop_read_path_design.md) specifies inbound reception, decoding, buffer
  ownership, and call handling.
- [event_loop_incremental_receiver_design.md](event_loop/event_loop_incremental_receiver_design.md) specifies the per-message
  receiver, its frame and inline-buffer readers, and their allocation and decode ownership.
- [allocator_pool_design.md](allocator_pool_design.md) defines the per-Context allocator pool, allocator interfaces,
  and message-buffer release ownership used by the event loop.
- [thread_factory_design.md](thread_factory_design.md) defines the internal thread abstraction used for background
  execution and its standard-library implementations.
- [stream_management.md](stream_management.md) defines low-level context stream IDs, routing, pending-message
  ownership, and close behavior.
- [interface_class_diagram.md](interface_class_diagram.md) documents the abstract worker-facing interfaces and the
  high-level relationship between those interfaces, their implementations, and generated FlatBuffer objects.
- [epoll_design.md](epoll_design.md) defines the Linux epoll abstraction and its registration ownership model.
- [connection_acceptor_design.md](connection_acceptor_design.md) defines transport-neutral connection acceptance
  and socket ownership handoff.

Mermaid `.mmd` files are the diagram sources of truth. Matching `.svg` files are rendered views linked from the
documents. EventLoop-specific diagram pairs are grouped in [event_loop/diagrams](event_loop/diagrams/).

## Relationship to the protocol

The runner implements the protocol described in the [v2 protocol design](../README.md). In particular:

- [protocol.md](../protocol/low_level/protocol.md) defines framing, streams, transport bindings, and close behavior.
- [call_lifecycle.md](../protocol/low_level/call_lifecycle.md) defines the generic call abstraction.
- [calls.md](../protocol/high_level/calls.md) defines `Run`, Function operations, and callbacks.
- [payloads.md](../protocol/high_level/payloads.md) defines JSON and named payload contracts.

The runner `Context` is the implementation boundary for those protocol rules. This design does not redefine their
wire format.

## Initial transport

The first concrete transport is a Unix-domain stream socket. The socket and acceptor contracts are intentionally
transport-neutral enough to support a future TCP/TLS binding without changing the protocol context contract.
