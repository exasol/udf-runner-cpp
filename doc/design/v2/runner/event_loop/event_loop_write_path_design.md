# EventLoop Write Path Design

## Context and goals

### Purpose and scope
This document describes outbound message admission, sender coordination, encoding, and transmission. Concrete selector
scheduling and per-call state are described in the [outbound selector design](event_loop_outbound_selector_design.md#choosing-the-next-call).
Shared EventLoop state and readiness orchestration are described in the [design overview](event_loop_design_overview.md#eventloop-readiness-methods).
The low-level protocol and data-stream rules linked there remain authoritative for wire behavior.


## Constraints and strategy

### Governing constraints
The low-level protocol defines message encoding and frame limits. EventLoop owns the socket; the sender owns selection
and transmission progress while the selector owns admission scheduling.

## Structure

### Write path components

| Component | Responsibility | Owns |
| --- | --- | --- |
| `OutboundMessageSender` | Admits outbound work and writes selected messages until the socket blocks | Selector interface, encoder interface, active-transmission factory, and optional active transmission |
| `OutboundMessageSelectorInterface` | Defines outbound admission, selection, call registration, credit, and retirement operations | No state |
| `WireMessageEncoderInterface` | Defines encoding of one selected message into a shared `EncodedTransmission`; called by `ActiveTransmission` and propagates failures | No state |
| `WireMessageEncoder` | Implements the encoder interface, guards reuse while a prior transmission is alive, and encodes one selected message | Reusable `FlatBufferBuilder`, weak reference to the latest transmission, and temporary conversion state |
| `ActiveTransmissionFactoryInterface` | Creates an active transmission for a selected message and supplies the reusable encoder | No state |
| `SocketActiveTransmissionFactory` | Implements the factory interface and creates socket-bound transmissions | Borrowed socket reference |
| `ActiveTransmissionInterface` (implemented by `ActiveTransmission`) | Encodes its selected message during construction, then reports completion or would-block and throws other socket failures | Shared `EncodedTransmission`, borrowed frame view and socket reference, segment index, and byte offset |

## Interfaces

### OutboundMessageSender

`OutboundMessageSender` is the only EventLoop-facing owner of outbound selection and transmission state. EventLoop
forwards admitted messages, call registration and retirement, and verified peer credit to it. Its write operation
contains the selection, encoding, and transmission loop; `has_pending_write()` supplies the readiness snapshot
without exposing the selector or active-transmission interfaces. It is true only while a selected transmission still
has bytes to write; queued but unselected work does not require writable interest because a newly selected
transmission is tried immediately.
The constructor takes ownership of an `OutboundMessageSelectorInterface`, a `WireMessageEncoderInterface`, and an
`ActiveTransmissionFactoryInterface`; it does not own or access the socket. EventLoop remains the socket owner and
constructs `SocketActiveTransmissionFactory` with a borrowed `Socket&`. When the sender creates a transmission, it
passes the selected message and a reference to its reusable encoder to the factory. The factory supplies both to the
`ActiveTransmission` constructor, which directly calls the encoder. The factory and every transmission it creates
remain within the socket's lifetime:

The sender requires non-null selector, encoder, and factory dependencies. If the factory returns a null transmission,
the sender throws an internal error that follows the EventLoop terminal-error path.

The concrete `WireMessageEncoder` retains one `FlatBufferBuilder` and reuses its allocation across messages. The
`ActiveTransmission` calls the `WireMessageEncoderInterface` supplied by the sender, so tests can inject a mock encoder
at that boundary. The encoder returns a `std::shared_ptr<EncodedTransmission>` and keeps a weak reference to the latest
result. Before reusing its builder, it checks that the weak reference has expired. If it is still live,
`EXASOL_UDF_ASSERT_ALWAYS` prints a stack trace and aborts; otherwise, the encoder clears and reuses the builder, creates
a new encoded-transmission object, stores its weak reference, and returns its shared pointer. The shared pointer is a
reuse guard; `EncodedTransmission::serialized_frame` still borrows bytes from the encoder-owned builder.

The sender maintains at most one active transmission and destroys it before asking the encoder to encode another
message. This releases the active transmission's shared pointer before builder reuse. The sender's active-transmission
member is destroyed before its encoder member, so the builder outlives every borrowed frame view. The concrete encoder
calls `Clear()` before encoding the next frame. In the pinned FlatBuffers 25.2.10 implementation, `Clear()` resets
builder state without deallocating the backing buffer; `Reset()` also deallocates it
([pinned implementation](https://github.com/google/flatbuffers/blob/v25.2.10/include/flatbuffers/flatbuffer_builder.h#L2442-L2468)).
The builder may grow for a larger frame and keeps that capacity for subsequent messages.

![EventLoop sending components](diagrams/event_loop_sending_components.svg)

[Mermaid source](diagrams/event_loop_sending_components.mmd)

```cpp
struct RecordBatchSlice {
    std::uint64_t stream_id;
    RecordBatchWrapper record_batch;
    bool is_end_of_group;
};

using SelectedOutbound = std::variant<ControlMessage, CallMessage, RecordBatchSlice>;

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
    virtual std::shared_ptr<EncodedTransmission> encode(SelectedOutbound&& message) = 0;
};

class WireMessageEncoder final : public WireMessageEncoderInterface {
public:
    std::shared_ptr<EncodedTransmission> encode(SelectedOutbound&& message) override;

private:
    flatbuffers::FlatBufferBuilder frame_builder_;
    std::weak_ptr<EncodedTransmission> last_encoded_transmission_;
};

class ActiveTransmissionInterface {
public:
    virtual ~ActiveTransmissionInterface() = default;
    virtual WriteStatus continue_write() = 0;
};

std::shared_ptr<EncodedTransmission> WireMessageEncoder::encode(SelectedOutbound&& message) {
    // The encoder cannot reuse its builder while a transmission still owns this result.
    EXASOL_UDF_ASSERT_ALWAYS(last_encoded_transmission_.expired());
    frame_builder_.Clear();
    /* Build frame and inline-buffer views using frame_builder_. */
    auto encoded = std::make_shared<EncodedTransmission>(/* built frame and inline buffers */);
    last_encoded_transmission_ = encoded;
    return encoded;
}

class ActiveTransmissionFactoryInterface {
public:
    virtual ~ActiveTransmissionFactoryInterface() = default;
    virtual std::unique_ptr<ActiveTransmissionInterface> create(
        SelectedOutbound&& message, WireMessageEncoderInterface& encoder) = 0;
};

class SocketActiveTransmissionFactory final : public ActiveTransmissionFactoryInterface {
public:
    explicit SocketActiveTransmissionFactory(socket::Socket& socket) : socket_(socket) {}
    std::unique_ptr<ActiveTransmissionInterface> create(
        SelectedOutbound&& message, WireMessageEncoderInterface& encoder) override;

private:
    socket::Socket& socket_; // Borrowed; EventLoop outlives the factory and its transmissions.
};

class ActiveTransmission final : public ActiveTransmissionInterface {
public:
    ActiveTransmission(socket::Socket& socket, WireMessageEncoderInterface& encoder,
                       SelectedOutbound&& message)
        : encoded_(encoder.encode(std::move(message))), socket_(socket)
    {
        EXASOL_UDF_ASSERT_ALWAYS(encoded_ != nullptr);
    }
    WriteStatus continue_write() override;

private:
    std::shared_ptr<EncodedTransmission> encoded_; // Owns inline buffers; frame bytes borrow encoder storage.
    socket::Socket& socket_; // Borrowed from EventLoop.
    std::size_t segment_index_{};
    std::size_t byte_offset_{};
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
            active_transmission_ = make_transmission_->create(std::move(*selected), *encoder_);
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

Encoding failures and non-would-block socket failures throw. Calling `encode()` while its previous transmission is
still shared triggers `EXASOL_UDF_ASSERT_ALWAYS` before the builder is reused; this programmer-invariant failure prints
a stack trace and aborts instead of entering the EventLoop terminal-error path. `ActiveTransmissionInterface::continue_write()`
reports `WouldBlock` for `EAGAIN` or `EWOULDBLOCK` while retaining its progress; `EINTR` is retried by the socket
operation. EventLoop converts propagated exceptions to `ErrorInfo` at this outbound boundary and stores the first
terminal error.

### OutboundMessageSelectorInterface

`OutboundMessageSender` owns an `OutboundMessageSelectorInterface` and forwards admitted messages, call registration,
peer credit, and call retirement through it. The interface returns one selected outbound variant at a time. The sender
passes that value and its reusable encoder to the active-transmission factory; `ActiveTransmission` calls
`WireMessageEncoder` directly during construction and then writes the resulting transmission before the sender requests
another selection.
The production implementation and its scheduling rules are specified in the
[outbound selector design](event_loop_outbound_selector_design.md#choosing-the-next-call).

The sender hides the selector interface and `SelectedOutbound` from EventLoop. Each selected alternative carries its
stream ID, including the per-call queue's ID on `RecordBatchSlice`.

#### Selector boundary types

```cpp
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
[outbound selector design](event_loop_outbound_selector_design.md#choosing-the-next-call), alongside the selector-specific diagrams. The
shared enqueue handoff and sender transmission remain here:

**Enqueue an outbound builder** ([Mermaid source](diagrams/event_loop_outbound_enqueue_sequence.mmd)) shows the shared handoff
from `Context` through the outbound queue, `EventLoop`, and `OutboundMessageSender` to
`OutboundMessageSelectorInterface`.

![Enqueue an outbound builder](diagrams/event_loop_outbound_enqueue_sequence.svg)

**Write and transmit an outbound message** ([Mermaid source](diagrams/event_loop_outbound_sender_sequence.mmd)) shows the
EventLoop-facing handoff among `OutboundMessageSender`, `OutboundMessageSelectorInterface`,
`ActiveTransmissionFactoryInterface`, `ActiveTransmissionInterface`, and `WireMessageEncoderInterface`. The active
transmission invokes the encoder during construction. The socket remains implicit because the factory binds it to the
active transmission.

![Write and transmit an outbound message](diagrams/event_loop_outbound_sender_sequence.svg)

Sender tests inject mock selector and encoder interfaces and an active-transmission factory; they verify that a
would-block transmission is retained and resumed, another selection happens only after completion, and a null factory
result becomes a terminal internal failure. Active-transmission tests verify that construction encodes the selected
message once and retains the returned shared pointer, frame view, and inline-buffer owners while writes are pending.
Encoder tests verify that a new encode succeeds after the previous shared pointer expires and that a live prior pointer
triggers the always-on assertion before the builder is reused.

## Behavior

### EventLoop outbound dispatch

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

## Cross-cutting concepts and decisions

### Transmission lifetime
The active transmission owns inline buffers and progress while borrowing frame bytes from the sender’s encoder. The
sender completes or abandons that transmission before encoding another message, keeping the borrowed frame view valid.

## Quality and risks

### Close, failure, and ownership

A selected frame is serialized into the sender-owned `WireMessageEncoder` builder by `ActiveTransmission` during
construction. `EncodedTransmission` carries a borrowed view of those finished frame bytes, the length prefix, and the
inline-buffer views and owners. The active transmission retains a shared pointer to that value until the write completes
or the loop aborts. The encoder's weak pointer detects any remaining shared owner and prevents reuse of the builder
until all owners release the value. The sender still creates at most one active transmission and destroys it before
creating another one and encoding the next message. The sender's active-transmission member is destroyed before its
encoder member, so the builder outlives every borrowed frame view; the shared pointer prevents reuse but does not own
the builder itself.

`CloseConnection` is the last accepted connection message. The selector's call-work barrier and stream-0 priority are
specified in the [outbound selector design](event_loop_outbound_selector_design.md#closeconnection-barrier). Because
the sender asks for another selection only after the active transmission completes, the close cannot pass an active
frame. Once the close frame completes, the loop sends no ordinary traffic and waits for the peer's close message to
complete the exchange.

Conversion, slicing, encoding, factory, and non-would-block socket failures throw to the EventLoop outbound boundary,
which stores the first terminal error. The loop stops ordinary socket work and releases unselected controls, batches,
and active owners. A selected message is not retried after an encoder or factory failure because the connection is
terminal. The sender treats a null active-transmission factory result as an internal failure. Successful factory
creation transfers the selected message to `ActiveTransmission`; the active transmission calls the encoder and owns the
returned `std::shared_ptr<EncodedTransmission>`. Inline-buffer ownership remains with that value, and the serialized
frame remains borrowed from the encoder until its last shared owner is destroyed.

An active transmission owns its inline-buffer owners and progress state until completion or abort. Its borrowed frame
view remains valid because another message is not encoded until that transmission completes.
