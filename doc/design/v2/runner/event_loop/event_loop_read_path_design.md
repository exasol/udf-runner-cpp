# EventLoop Read Path Design

## Context and goals

### Read-path boundary
This component describes inbound dispatch, `InboundMessageReceiver` lifecycle, and inbound call
handling; the per-message reader pipeline, frame decoding, and inline-buffer ownership belong to the
[IncrementalReceiver design](event_loop_incremental_receiver_design.md#reader-components) .

### Terminal error boundary
Inbound components throw on failure, and EventLoop converts protocol, socket, and other exceptions
to the first terminal `ErrorInfo` at the inbound dispatch boundary; `ErrorInfo` remains in public
operation results and the background-thread result crossing the thread boundary.

## Constraints and strategy

### Protocol and stream validation
The [low-level protocol](../../protocol/low_level/protocol.md) and
[data-stream rules](../../protocol/low_level/data_stream.md) define valid frames and call order;
EventLoop validates each decoded message before applying call-state changes or publishing it to
Context.

## Structure

### Inbound dispatch relationships
The receiver reads one message at a time for EventLoop, which validates the message and routes it to
the inbound queue and outbound sender as required.

| Class or type | Responsibility | Contract |
| --- | --- | --- |
| [`InboundMessageReceiver`](#class-inboundmessagereceiver) | Owns one active per-message reader | Reader lifecycle and socket boundary |
| [`InboundReceiveResult`](#class-inboundreceiveresult) | Reports message, backpressure, or peer closure | Optional-message invariant |
| [`IncrementalReceiverInterface`](#class-incrementalreceiverinterface) | Abstracts the concrete per-message reader | Borrowed socket and result contract |

![EventLoop read path structure](diagrams/event_loop_read_path_structure.svg)

[Mermaid source](diagrams/event_loop_read_path_structure.mmd)

### Class: InboundMessageReceiver

#### Context and goals

##### Per-message reader lifecycle
`InboundMessageReceiver` creates one reader at the start of each message, retains it while the
socket would block, and drops it on completion, peer closure, or failure.

#### Constraints and strategy

##### Socket ownership boundary
EventLoop owns the socket and passes it by reference; `InboundMessageReceiver` performs no socket
reads, because its per-message reader owns frame and inline-buffer read phases.

#### Structure

##### Reader and decoder ownership
The receiver owns the allocator-pool reference, decoder, factory, and active reader; its member
order keeps the decoder alive until the active reader is destroyed.

```mermaid
classDiagram
    class InboundMessageReceiver
    class AllocatorPool
    class WireMessageDecoder
    class IncrementalReceiverFactory
    class IncrementalReceiverInterface
    InboundMessageReceiver ..> AllocatorPool : borrowed
    InboundMessageReceiver *-- WireMessageDecoder
    InboundMessageReceiver *-- IncrementalReceiverFactory
    InboundMessageReceiver *-- IncrementalReceiverInterface : active reader
```

#### Interfaces

##### InboundMessageReceiver C++ contract
The factory creates an `IncrementalReceiver` using an allocator lease acquired for each new message;
tests may inject an `IncrementalReceiverInterface` implementation.

```cpp
class InboundMessageReceiver final {
public:
    using IncrementalReceiverFactory = std::function<std::unique_ptr<IncrementalReceiverInterface>(
        AllocatorPool&, WireMessageDecoder&)>;
    InboundMessageReceiver(AllocatorPool& allocator_pool, IncrementalReceiverFactory receiver_factory);
    [[nodiscard]] InboundReceiveResult receive_next(socket::Socket& socket);

private:
    AllocatorPool& allocator_pool_;
    WireMessageDecoder decoder_;
    IncrementalReceiverFactory receiver_factory_;
    std::unique_ptr<IncrementalReceiverInterface> current_message_receiver_;
};
```

#### Behavior

##### Retain and release the active reader
A `WouldBlock` result retains the same reader and partial input; a complete message or peer-close
result drops the reader, and an exception also drops it before propagating.

```cpp
InboundReceiveResult InboundMessageReceiver::receive_next(socket::Socket& socket) {
    if (!current_message_receiver_) {
        current_message_receiver_ = receiver_factory_(allocator_pool_, decoder_);
    }
    try {
        auto result = current_message_receiver_->receive_next(socket);
        if (result.status != InboundReceiveResult::Status::WouldBlock) {
            current_message_receiver_.reset();
        }
        return result;
    } catch (...) {
        current_message_receiver_.reset();
        throw;
    }
}
```

##### Common receive lifecycle
The sequence shows factory creation at message start, retention across `WouldBlock` , and reader
destruction on completion or terminal result, followed by shared stream and call-order validation.

![Common inbound lifecycle and validation handoff](diagrams/event_loop_receive_common_sequence.svg)

[Mermaid source](diagrams/event_loop_receive_common_sequence.mmd)

#### Cross-cutting concepts and decisions

##### Allocator lease acquisition
The production factory acquires one allocator and reads the pool's global-lifetime policy, then
injects both as `MessageAllocatorLease` ; the
[allocator-pool contract](../allocator_pool_design.md#allocator-interfaces-and-buffer-release)
defines buffer-release ownership.

##### Production reader factory
The production factory creates one `IncrementalReceiver` for the newly acquired allocator lease and
borrowed decoder.

```cpp
std::unique_ptr<IncrementalReceiverInterface> make_incremental_receiver(
    AllocatorPool& pool, WireMessageDecoder& decoder) {
    MessageAllocatorLease allocator{pool.acquire(), pool.allocators_have_global_lifetime()};
    return std::make_unique<IncrementalReceiver>(std::move(allocator), decoder);
}
```

#### Quality and risks

##### Partial-input cleanup
Dropping the reader on completion, peer closure, or exception releases partial input before the next
message begins or the terminal error crosses the thread boundary.

### Class: InboundReceiveResult

#### Context and goals

##### Receive outcome
`InboundReceiveResult` represents exactly one complete message, socket backpressure, or peer closure
at the receiver boundary.

#### Constraints and strategy

##### Optional message invariant
The optional `InboundMessage` is set only when status is `MessageReady` .

#### Structure

##### Status and payload
The result stores one status and an optional typed message.

```mermaid
classDiagram
    class InboundReceiveResult
    class InboundMessage
    InboundReceiveResult o-- InboundMessage : optional
```

#### Interfaces

##### Result declaration
The result uses an enum to make the three receiver outcomes explicit.

```cpp
struct InboundReceiveResult {
    enum class Status { MessageReady, WouldBlock, PeerClosed };
    Status status;
    std::optional<InboundMessage> message;
};
```

#### Behavior

##### Outcome interpretation
EventLoop processes `MessageReady` , ends the current read pass on `WouldBlock` , and handles EOF on
`PeerClosed` .

#### Cross-cutting concepts and decisions

##### Typed handoff
Only complete, decoded `InboundMessage` values cross this result boundary.

#### Quality and risks

##### Status and payload consistency
Consumers interpret the optional payload only for `MessageReady` ; other statuses carry no protocol
message.

### Class: IncrementalReceiverInterface

#### Context and goals

##### Reader implementation boundary
The interface allows `InboundMessageReceiver` to keep its lifecycle independent of the concrete
per-message reader implementation.

#### Constraints and strategy

##### Borrowed socket access
The receiver passes the EventLoop-owned socket by reference, and the implementation does not take
socket ownership.

#### Structure

##### Receiver relationship
The interface sits between `InboundMessageReceiver` and the concrete `IncrementalReceiver`
implementation.

```mermaid
classDiagram
    class InboundMessageReceiver
    class IncrementalReceiverInterface
    class IncrementalReceiver
    InboundMessageReceiver o--> IncrementalReceiverInterface
    IncrementalReceiver ..|> IncrementalReceiverInterface
```

#### Interfaces

##### Receive operation
`receive_next()` returns one `InboundReceiveResult` and may propagate protocol or socket failures.

```cpp
class IncrementalReceiverInterface {
public:
    virtual ~IncrementalReceiverInterface() = default;
    [[nodiscard]] virtual InboundReceiveResult receive_next(socket::Socket& socket) = 0;
};
```

#### Behavior

##### Reader progress result
The concrete implementation returns `WouldBlock` while retaining progress, `MessageReady` after
message construction, and `PeerClosed` when EOF occurs at a message boundary.

#### Cross-cutting concepts and decisions

##### Concrete reader authority
The concrete incremental stages and allocation policy are specified by the
[IncrementalReceiver design](event_loop_incremental_receiver_design.md#reader-components) .

#### Quality and risks

##### Exception boundary
Exceptions propagate through the interface to EventLoop, which translates them once into the
terminal result.

## Interfaces

### ProtocolError type
`ProtocolError` identifies malformed or invalid peer messages and propagates to EventLoop's inbound
error boundary.

```cpp
class ProtocolError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
```

### Context result contract
`InboundMessageReceiver` is the authoritative owner of the
[receiver lifecycle interface](#inboundmessagereceiver-c-contract) , and the
[IncrementalReceiver design](event_loop_incremental_receiver_design.md#class-incrementalreceiver)
owns per-message decode interfaces.

## Behavior

### Read until block or terminal result
EventLoop processes each complete message before asking for another; protocol, allocation, and
socket failures become terminal `ErrorInfo` values at this dispatch boundary.

#### Inbound read loop sketch
The sketch captures the complete-message, `WouldBlock` , peer-EOF, and exception paths for one
readiness dispatch.

```cpp
void EventLoop::receive_inbound_until_block_or_terminal() {
    bool read_complete = false;
    try {
        while (!read_complete && !has_terminal_error()) {
            auto result = inbound_receiver_.receive_next(socket_);
            switch (result.status) {
                case InboundReceiveResult::Status::MessageReady:
                    process_inbound_message(std::move(*result.message));
                    break;
                case InboundReceiveResult::Status::WouldBlock:
                    read_complete = true;
                    break;
                case InboundReceiveResult::Status::PeerClosed:
                    handle_peer_eof();
                    read_complete = true;
                    break;
            }
        }
    } catch (const ProtocolError& error) {
        store_first_error({"PROTOCOL_ERROR", error.what()});
    } catch (const std::system_error& error) {
        store_first_error({"IO_ERROR", error.what()});
    } catch (const std::exception& error) {
        store_first_error({"INTERNAL_ERROR", error.what()});
    } catch (...) {
        store_first_error({"INTERNAL_ERROR", "unknown inbound failure"});
    }
}
```

### Validate and dispatch a complete message
EventLoop validates stream identity and call order, registers opening calls before applying peer
credit, retires closing calls before publication, and publishes only the validated message with any
reconciled allowance.

#### Inbound message dispatch sketch
Validation throws `ProtocolError` for an invalid stream or message order, which the enclosing
inbound boundary records as the first terminal error.

```cpp
void EventLoop::process_inbound_message(InboundMessage message) {
    validate_stream_and_call_order(message);
    if (message.is_new_open_call()) outbound_sender_.register_call(message.stream_id());
    std::optional<std::uint32_t> allowance;
    if (!message.is_close_call()) {
        if (auto grant = verified_peer_credit_if_present(message)) {
            allowance = outbound_sender_.add_peer_credit(message.stream_id(), *grant);
        }
    }
    if (message.is_close_call()) outbound_sender_.retire_call(message.stream_id());
    if (message.is_close_connection()) {
        peer_close_received_ = true;
        outbound_sender_.begin_peer_close();
    }
    publish_inbound(std::move(message), allowance);
}
```

### Open a peer call
After validation, EventLoop registers the new call before applying any peer credit carried by the
opening message.

![Receive an opening call](diagrams/event_loop_receive_open_call_sequence.svg)

[Mermaid source](diagrams/event_loop_receive_open_call_sequence.mmd)

### Receive a message for an active call
EventLoop applies verified peer credit before publishing an active-call message to Context.

![Receive an active-call message](diagrams/event_loop_receive_call_message_sequence.svg)

[Mermaid source](diagrams/event_loop_receive_call_message_sequence.mmd)

### Close a peer call
EventLoop retires the call before publishing its close message; later credit for that retired ID is
ignored and cannot recreate the state.

![Receive a closing call](diagrams/event_loop_receive_close_call_sequence.svg)

[Mermaid source](diagrams/event_loop_receive_close_call_sequence.mmd)

## Cross-cutting concepts and decisions

### Retired call behavior
The [peer-call close contract](#close-a-peer-call) retires the selector state and ignores later
credit for the closed ID.

## Quality and risks

### Error translation and cleanup
The [active reader lifecycle](#retain-and-release-the-active-reader) releases partial input;
EventLoop stores the first protocol, I/O, or internal error as `ErrorInfo` at the inbound dispatch
boundary.
