# EventLoop Write Path Design

This document describes outbound message admission, sender coordination, encoding, and transmission. Concrete selector
scheduling and per-call state are described in the [outbound selector design](event_loop_outbound_selector_design.md).
Shared EventLoop state and readiness orchestration are described in the [design overview](event_loop_design_overview.md).
The low-level protocol and data-stream rules linked there remain authoritative for wire behavior.

## Write path components

| Component | Responsibility | Owns |
| --- | --- | --- |
| `OutboundMessageSender` | Admits outbound work and writes selected messages until the socket blocks | Selector interface, encoder interface, active-transmission factory, and optional active transmission |
| `OutboundMessageSelectorInterface` | Defines outbound admission, selection, call registration, credit, and retirement operations | No state |
| `WireMessageEncoderInterface` | Defines encoding of one selected message into an `EncodedTransmission`; failures propagate | No state |
| `WireMessageEncoder` | Implements the encoder interface and encodes one selected message; throws on failure | Reusable `FlatBufferBuilder` and temporary conversion state |
| `ActiveTransmissionFactoryInterface` | Creates an active transmission from encoded buffers | No state |
| `SocketActiveTransmissionFactory` | Implements the factory interface and creates socket-bound transmissions | Borrowed socket reference |
| `ActiveTransmissionInterface` (implemented by `ActiveTransmission`) | Reports completion or would-block and throws other socket failures | Inline-buffer owners, borrowed frame view and socket reference, segment index, and byte offset |

## EventLoop outbound dispatch

The overview calls these private helpers after inbound processing. Outbound queue admission precedes transmission:

`admit_outbound_messages()` drains the eventfd when reported ready, then admits all queued messages until the queue is
empty or a terminal error is stored:

```cpp
void EventLoop::admit_outbound_messages(bool notification_ready) {
    if (notification_ready) drain_outbound_notification_until_would_block();
    OutboundMessage message;
    while (!has_terminal_error() && outbound_queue_.try_dequeue(message)) {
        outbound_sender_.admit(std::move(message));
    }
}
```

`EventLoop` asks `OutboundMessageSender` to write after queue admission. The sender tries a newly selected message
immediately, even without socket-writable readiness; it resumes an existing transmission only when the socket was
reported writable. It completes one frame before selecting another, and runs until the socket would block or no
message is selectable. The sender has no separate per-dispatch byte budget:

```cpp
void EventLoop::write_outbound_until_would_block(bool socket_writable) {
    if (has_terminal_error()) return;
    try {
        outbound_sender_.write_until_would_block(socket_writable);
    } catch (const std::system_error& error) {
        store_first_error({"IO_ERROR", error.what()});
    } catch (const std::exception& error) {
        store_first_error({"INTERNAL_ERROR", error.what()});
    } catch (...) {
        store_first_error({"INTERNAL_ERROR", "unknown outbound failure"});
    }
}
```

## OutboundMessageSender

`OutboundMessageSender` is the only EventLoop-facing owner of outbound selection and transmission state. EventLoop
forwards admitted messages, call registration and retirement, and verified peer credit to it. Its write operation
contains the selection, encoding, and transmission loop; `has_pending_write()` supplies the readiness snapshot
without exposing the selector or active-transmission interfaces. It is true only while a selected transmission still
has bytes to write; queued but unselected work does not require writable interest because a newly selected
transmission is tried immediately.
The constructor takes ownership of an `OutboundMessageSelectorInterface`, a `WireMessageEncoderInterface`, and an
`ActiveTransmissionFactoryInterface`; it does not own or access the socket. EventLoop remains the socket owner and
constructs `SocketActiveTransmissionFactory` with a borrowed `Socket&`. The factory and every transmission it creates
remain within the socket's lifetime:

The sender requires non-null selector, encoder, and factory dependencies. If the factory returns a null transmission,
the sender throws an internal error that follows the EventLoop terminal-error path.

The concrete `WireMessageEncoder` retains a `FlatBufferBuilder` and reuses its allocation across messages. The sender
uses the `WireMessageEncoderInterface`, so tests can inject a mock encoder. The returned `serialized_frame` view remains
valid until the next `encode()` call or encoder destruction; the sender does not encode again until the previous active
transmission is destroyed. The concrete encoder calls `Clear()` before encoding the next frame. In the pinned FlatBuffers
25.2.10 implementation, `Clear()` resets builder state without deallocating the backing buffer; `Reset()` also
deallocates it ([pinned implementation](https://github.com/google/flatbuffers/blob/v25.2.10/include/flatbuffers/flatbuffer_builder.h#L2442-L2468)).
The builder may grow for a larger frame and keeps that capacity for subsequent messages.

![EventLoop sending components](diagrams/event_loop_sending_components.svg)

[Mermaid source](diagrams/event_loop_sending_components.mmd)

```cpp
enum class WriteStatus { Complete, WouldBlock };

struct EncodedTransmission {
    std::array<std::byte, 4> frame_length_prefix; // Little-endian serialized Frame length only.
    std::span<const std::byte> serialized_frame; // Borrowed from WireMessageEncoder's FlatBufferBuilder.
    std::vector<RecordBatchWrapper> inline_buffer_owners;
    std::vector<std::span<const std::byte>> inline_buffers; // Views backed by inline_buffer_owners.
};

class WireMessageEncoderInterface {
public:
    virtual ~WireMessageEncoderInterface() = default;
    virtual EncodedTransmission encode(SelectedOutbound&& message) = 0;
};

class WireMessageEncoder final : public WireMessageEncoderInterface {
public:
    EncodedTransmission encode(SelectedOutbound&& message) override;

private:
    flatbuffers::FlatBufferBuilder frame_builder_;
};

class ActiveTransmissionInterface {
public:
    virtual ~ActiveTransmissionInterface() = default;
    virtual WriteStatus continue_write() = 0;
};

class ActiveTransmissionFactoryInterface {
public:
    virtual ~ActiveTransmissionFactoryInterface() = default;
    virtual std::unique_ptr<ActiveTransmissionInterface> create(EncodedTransmission&& encoded) = 0;
};

class SocketActiveTransmissionFactory final : public ActiveTransmissionFactoryInterface {
public:
    explicit SocketActiveTransmissionFactory(socket::Socket& socket) : socket_(socket) {}
    std::unique_ptr<ActiveTransmissionInterface> create(EncodedTransmission&& encoded) override;

private:
    socket::Socket& socket_; // Borrowed; EventLoop outlives the factory and its transmissions.
};

class OutboundMessageSelectorInterface;

class OutboundMessageSender final {
public:
    OutboundMessageSender(std::unique_ptr<OutboundMessageSelectorInterface> selector,
                          std::unique_ptr<WireMessageEncoderInterface> encoder,
                          std::unique_ptr<ActiveTransmissionFactoryInterface> make_transmission)
        : selector_(std::move(selector)), encoder_(std::move(encoder)),
          make_transmission_(std::move(make_transmission)) {}
    ~OutboundMessageSender(); // Defined after OutboundMessageSelectorInterface is complete.

    void admit(OutboundMessage&& message);
    void register_call(std::uint64_t stream_id);
    std::uint32_t add_peer_credit(std::uint64_t stream_id, std::uint32_t bytes);
    void retire_call(std::uint64_t stream_id);
    [[nodiscard]] bool has_pending_write() const noexcept;
    void write_until_would_block(bool socket_writable);

private:
    std::unique_ptr<OutboundMessageSelectorInterface> selector_;
    std::unique_ptr<WireMessageEncoderInterface> encoder_;
    std::unique_ptr<ActiveTransmissionFactoryInterface> make_transmission_;
    std::unique_ptr<ActiveTransmissionInterface> active_transmission_;
};

void OutboundMessageSender::write_until_would_block(bool socket_writable) {
    bool may_write = socket_writable;
    while (true) {
        if (!active_transmission_) {
            auto selected = selector_->next();
            if (!selected) return;
            auto encoded = encoder_->encode(std::move(*selected));
            active_transmission_ = make_transmission_->create(std::move(encoded));
            if (!active_transmission_) throw std::logic_error("active-transmission factory returned null");
            may_write = true; // Try the first nonblocking write immediately.
        }
        if (!may_write) return;

        if (active_transmission_->continue_write() == WriteStatus::WouldBlock) return;
        active_transmission_.reset(); // Release the borrowed frame view before the builder is reused.
        may_write = true;
    }
}
```

Encoding failures and non-would-block socket failures throw. `ActiveTransmissionInterface::continue_write()` reports
`WouldBlock` for `EAGAIN` or `EWOULDBLOCK` while retaining its progress; `EINTR` is retried by the socket operation.
EventLoop converts propagated exceptions to `ErrorInfo` at this outbound boundary and stores the first terminal error.

## OutboundMessageSelectorInterface

`OutboundMessageSender` owns an `OutboundMessageSelectorInterface` and forwards admitted messages, call registration,
peer credit, and call retirement through it. The interface returns one selected outbound variant at a time; the sender
passes that value to `WireMessageEncoder`, then writes the resulting transmission before requesting another selection.
The production implementation and its scheduling rules are specified in the
[outbound selector design](event_loop_outbound_selector_design.md).

The sender hides the selector interface and `SelectedOutbound` from EventLoop. Each selected alternative carries its
stream ID, including the per-call queue's ID on `RecordBatchSlice`.

### Selector boundary types

```cpp
struct RecordBatchSlice {
    std::uint64_t stream_id;
    RecordBatchWrapper record_batch;
    bool is_end_of_group;
};

using SelectedOutbound = std::variant<ControlMessage, CallMessage, RecordBatchSlice>;

class OutboundMessageSelectorInterface {
public:
    virtual ~OutboundMessageSelectorInterface() = default;
    virtual void register_call(std::uint64_t stream_id) = 0;
    virtual void admit(OutboundMessage&& message) = 0;
    virtual std::uint32_t add_peer_credit(std::uint64_t stream_id, std::uint32_t bytes) = 0;
    virtual std::optional<SelectedOutbound> next() = 0;
    virtual void retire_call(std::uint64_t stream_id) = 0;
};
```

Selector admission, scheduling, and the per-call state implementation are described in the
[outbound selector design](event_loop_outbound_selector_design.md), alongside the selector-specific diagrams. The
shared enqueue handoff and sender transmission remain here:

**Enqueue an outbound builder** ([Mermaid source](diagrams/event_loop_outbound_enqueue_sequence.mmd)) shows the shared handoff
from `Context` through the outbound queue, `EventLoop`, and `OutboundMessageSender` to
`OutboundMessageSelectorInterface`.

![Enqueue an outbound builder](diagrams/event_loop_outbound_enqueue_sequence.svg)

**Write and transmit an outbound message** ([Mermaid source](diagrams/event_loop_outbound_sender_sequence.mmd)) shows the
EventLoop-facing handoff among `OutboundMessageSender`, `OutboundMessageSelectorInterface`, `WireMessageEncoderInterface`,
`ActiveTransmissionFactoryInterface`, and `ActiveTransmissionInterface`. The socket remains implicit because the
factory binds it to the active transmission.

![Write and transmit an outbound message](diagrams/event_loop_outbound_sender_sequence.svg)

Sender tests inject mock selector and encoder interfaces and an active-transmission factory; they verify that a
would-block transmission is retained and resumed, another selection happens only after completion, and a null factory
result becomes a terminal internal failure.

## Close, failure, and ownership

A selected frame is serialized into the sender-owned `WireMessageEncoder` builder. `EncodedTransmission` carries a
borrowed view of those finished frame bytes, the length prefix, and the inline-buffer views and owners. The active
transmission keeps the borrowed frame view unchanged and retains inline-buffer owners until the write completes or the
loop aborts. The sender does not clear or reuse the builder while that view is active; after completion it destroys
the transmission before encoding another message. The sender's active-transmission member is destroyed before its
encoder member, so the builder outlives every borrowed frame view.

`CloseConnection` is the last accepted connection message. The selector's call-work barrier and stream-0 priority are
specified in the [outbound selector design](event_loop_outbound_selector_design.md#closeconnection-barrier). Because
the sender asks for another selection only after the active transmission completes, the close cannot pass an active
frame. Once the close frame completes, the loop sends no ordinary traffic and waits for the peer's close message to
complete the exchange.

Conversion, slicing, encoding, factory, and non-would-block socket failures throw to the EventLoop outbound boundary,
which stores the first terminal error. The loop stops ordinary socket work and releases unselected controls, batches,
and active owners. A selected message is not retried after an encoder or factory failure because the connection is
terminal. The sender treats a null active-transmission factory result as an internal failure. Successful factory
creation transfers inline-buffer ownership from `EncodedTransmission` to the active transmission; the serialized
frame remains borrowed from the encoder until the active transmission is destroyed.

An active transmission owns its inline-buffer owners and progress state until completion or abort. Its borrowed frame
view remains valid because another message is not encoded until that transmission completes.
