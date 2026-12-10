# EventLoop Read Path Design

## Context and goals

### Purpose and scope
This document describes EventLoop inbound dispatch, `InboundMessageReceiver` lifecycle, and inbound call handling.
The per-message reader pipeline, frame decoding, and inline-buffer ownership are specified in the
[IncrementalReceiver design](event_loop_incremental_receiver_design.md#reader-interfaces-and-orchestration). Shared EventLoop state and readiness
orchestration are described in the [design overview](event_loop_design_overview.md#eventloop-readiness-methods). The low-level protocol and
data-stream rules linked there remain authoritative for wire behavior.

Inbound components throw exceptions for failures. `ProtocolError` identifies malformed or invalid peer messages;
socket failures use `std::system_error`. The EventLoop converts these and other exceptions to its terminal
`ErrorInfo` once, at the inbound dispatch boundary. `ErrorInfo` remains in public operation results and the
background-thread result that crosses the thread boundary; those contracts do not change:

```cpp
class ProtocolError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
```


## Constraints and strategy

### Governing constraints
The low-level protocol defines valid frames and call ordering. EventLoop validates each decoded message before applying call state changes or publishing it to Context.

## Structure

### InboundMessageReceiver

| Component | Responsibility | Owns |
| --- | --- | --- |
| `InboundMessageReceiver` | Creates a reader for each message, retains it across `WouldBlock`, and drops it on completion or a terminal result | Allocator pool reference, decoder, factory, and active reader |

`EventLoop` owns the socket and passes it by reference. `InboundMessageReceiver` performs no socket reads; its
per-message readers own the frame and inline-buffer read phases. Their decoder interactions and buffer ownership are
specified in the [IncrementalReceiver design](event_loop_incremental_receiver_design.md#reader-interfaces-and-orchestration).

```cpp
struct InboundReceiveResult {
    enum class Status { MessageReady, WouldBlock, PeerClosed };
    Status status;
    std::optional<InboundMessage> message; // Set only for MessageReady.
};

class IncrementalReceiverInterface {
public:
    virtual ~IncrementalReceiverInterface() = default;
    [[nodiscard]] virtual InboundReceiveResult receive_next(socket::Socket& socket) = 0;
};

class InboundMessageReceiver final {
public:
    using IncrementalReceiverFactory = std::function<std::unique_ptr<IncrementalReceiverInterface>(
        AllocatorPool&, WireMessageDecoder&)>;

    InboundMessageReceiver(AllocatorPool& allocator_pool, IncrementalReceiverFactory receiver_factory);
    [[nodiscard]] InboundReceiveResult receive_next(socket::Socket& socket);

private:
    AllocatorPool& allocator_pool_;
    WireMessageDecoder decoder_; // See the IncrementalReceiver design for its contract.
    IncrementalReceiverFactory receiver_factory_;
    std::unique_ptr<IncrementalReceiverInterface> current_message_receiver_;
};
```

The factory creates one `IncrementalReceiver` at the start of each message, before any bytes are consumed. The
production factory acquires one allocator and reads the pool's global-lifetime policy, then injects both as a
`MessageAllocatorLease`. Tests can inject a mock `IncrementalReceiverInterface`. A `WouldBlock` result retains the same
reader and partial input; a complete message or terminal result drops it. The next call creates a fresh reader. Member
declaration order keeps the decoder alive until after the active reader is destroyed:

```cpp
std::unique_ptr<IncrementalReceiverInterface> make_incremental_receiver(
    AllocatorPool& pool, WireMessageDecoder& decoder) {
    MessageAllocatorLease allocator{pool.acquire(), pool.allocators_have_global_lifetime()};
    return std::make_unique<IncrementalReceiver>(std::move(allocator), decoder);
}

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
        current_message_receiver_.reset(); // Release partial input, then preserve the exception.
        throw;
    }
}
```

### Inbound dispatch structure
The receiver decodes complete messages for EventLoop, which validates and routes them to the inbound queue and outbound
sender as required.

![EventLoop read path structure](diagrams/event_loop_read_path_structure.svg)

[Mermaid source](diagrams/event_loop_read_path_structure.mmd)

## Interfaces

### Inbound message contract
`InboundReceiveResult` reports one complete message, socket backpressure, or peer closure. `InboundMessageReceiver`
retains a single reader only across `WouldBlock` and passes completed typed messages to EventLoop.

## Behavior

### EventLoop inbound dispatch

The overview calls these helpers when the socket is readable or hung up. Inbound messages are processed one at a time
before the event loop asks the receiver for another:

`receive_inbound_until_block_or_terminal()` handles one message at a time so call registration, credit updates, and
retirement happen before the next received message is processed. Receive, decode, allocation, and validation failures
throw. The EventLoop is the boundary that converts them to `ErrorInfo` and stores the first terminal error:

```cpp
void EventLoop::receive_inbound_until_block_or_terminal() {
    bool read_complete = false;
    try {
        while (!read_complete && !has_terminal_error()) {
            auto result = inbound_receiver_.receive_next(socket_);
            switch (result.status) {
                case InboundReceiveResult::Status::MessageReady:
                    process_inbound_message(std::move(*result.message));
                    break; // Process this message before requesting the next one.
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

`process_inbound_message()` owns the per-message validation and state changes. It registers a new opening call before
applying that message's peer credit and retires a closing call before publishing it. Validation throws `ProtocolError`,
which is converted by the enclosing inbound boundary:

```cpp
void EventLoop::process_inbound_message(InboundMessage message) {
    validate_stream_and_call_order(message); // Throws ProtocolError on invalid stream or message order.
    if (message.is_new_open_call()) outbound_sender_.register_call(message.stream_id());
    std::optional<std::uint32_t> allowance;
    if (!message.is_close_call()) {
        if (auto grant = verified_peer_credit_if_present(message)) {
            allowance = outbound_sender_.add_peer_credit(message.stream_id(), *grant);
        }
    }
    if (message.is_close_call()) outbound_sender_.retire_call(message.stream_id());
    if (message.is_close_connection()) peer_close_received_ = true;
    publish_inbound(std::move(message), allowance);
}
```

### Inbound call sequences

The [common inbound lifecycle and handoff sequence](diagrams/event_loop_receive_common_sequence.mmd) shows the
`InboundMessageReceiver` creating a reader through its factory when a message starts, retaining the reader across
`WouldBlock`, and dropping it after completion or a terminal result. It also shows shared stream and call-order
validation before a message enters one of the call-specific flows.

![Common inbound lifecycle and validation handoff](diagrams/event_loop_receive_common_sequence.svg)

The following sequences start after successful validation and show opening-call registration, credit for an active
call, and call retirement:

**Receive an opening call** ([Mermaid source](diagrams/event_loop_receive_open_call_sequence.mmd)) registers the call before
applying any credit carried by the opening message.

![Receive an opening call](diagrams/event_loop_receive_open_call_sequence.svg)

**Receive a message for an active call** ([Mermaid source](diagrams/event_loop_receive_call_message_sequence.mmd)) applies
verified peer credit before publishing the message to Context.

![Receive a message for an active call](diagrams/event_loop_receive_call_message_sequence.svg)

**Receive a closing call** ([Mermaid source](diagrams/event_loop_receive_close_call_sequence.mmd)) retires the call before
publishing its close message and ignores later credit for that retired ID.

![Receive a closing call](diagrams/event_loop_receive_close_call_sequence.svg)

## Cross-cutting concepts and decisions

### Closing a peer call

A verified peer `CloseCall` makes the selector retire that call's state, dropping its unsent controls and batches.
Later credit for the retired ID is ignored and does not recreate the state.

## Quality and risks

### Terminal failure handling
The inbound dispatch boundary stores the first protocol, I/O, or internal error as `ErrorInfo`. A reader is discarded
on completion, peer closure, or exception, releasing any partial input.
