# EventLoop Write Path Design

## Context and goals

### Outbound path boundary
This component describes outbound message admission, sender coordination, encoding, and
transmission; the
[outbound selector design](event_loop_outbound_selector_design.md#class-outboundmessageselector)
owns concrete scheduling and per-call state.

### Shared EventLoop policy
Shared EventLoop state and readiness orchestration are authoritative in the
[design overview](event_loop_design_overview.md#readiness-dispatch-order) .

## Constraints and strategy

### Protocol framing
The [low-level protocol](../../protocol/low_level/protocol.md) defines message encoding, frame-size
limits, and wire order; frame length excludes trailing inline buffers.

### Socket ownership
EventLoop owns the connected socket; the sender owns selection and transmission progress and
receives a socket-bound active-transmission factory.

## Structure

### Write path components
`OutboundMessageSender` owns the selector interface, encoder interface, active-transmission factory,
and optional transmission; each child contract is defined in its class subsection below.

| Component | Responsibility | Owns |
| --- | --- | --- |
| [`OutboundMessageSender`](#class-outboundmessagesender) | Admits outbound work and writes selected messages until the socket blocks | Selector, encoder, factory, optional active transmission |
| [`OutboundMessageSelectorInterface`](#class-outboundmessageselectorinterface) | Defines admission, selection, registration, credit, and retirement | No state |
| [`WireMessageEncoderInterface`](#class-wiremessageencoderinterface) | Encodes one selected message into an `EncodedTransmission` | No state |
| [`WireMessageEncoder`](#class-wiremessageencoder) | Reuses the frame builder while guarding live frame views | Shared builder owner, weak transmission reference, temporary conversion state |
| [`ActiveTransmissionFactoryInterface`](#class-activetransmissionfactoryinterface) | Creates a transmission and supplies the reusable encoder | No state |
| [`SocketActiveTransmissionFactory`](#class-socketactivetransmissionfactory) | Creates socket-bound transmissions | Borrowed socket reference |
| [`ActiveTransmissionInterface`](#class-activetransmissioninterface) | Reports complete or would-block and throws other socket failures | Transmission and progress state |
| [`ActiveTransmission`](#class-activetransmission) | Encodes one selected message and tracks partial writes | Const encoded owner, frame-length prefix, and segment progress |
| [`EncodedTransmission`](#class-encodedtransmission) | Provides immutable frame and inline-buffer views | Private shared builder owner, optional batch owner, and spans |

### Sender and transmission structure
The component diagram shows the sender's selection and encoding boundaries, the shared builder owner
retained by the encoded result, and the socket reference bound to each active transmission.

![EventLoop sending components](diagrams/event_loop_sending_components.svg)

[Mermaid source](diagrams/event_loop_sending_components.mmd)

### Class: OutboundMessageSender

#### Context and goals

##### Outbound write coordinator
`OutboundMessageSender` admits messages, forwards call registration, credit and retirement, selects
one message at a time, and writes it until completion or socket backpressure.

#### Constraints and strategy

##### Non-owning socket boundary
The sender does not own or access the socket; EventLoop supplies a factory that binds the
EventLoop-owned socket to each transmission.

#### Structure

##### Sender dependencies
The sender owns a selector, reusable encoder, factory, and at most one active transmission; member
order destroys the active transmission before the encoder, while its encoded result also retains the
builder independently.

```mermaid
classDiagram
    class OutboundMessageSender
    class OutboundMessageSelectorInterface
    class WireMessageEncoderInterface
    class ActiveTransmissionFactoryInterface
    class ActiveTransmissionInterface
    OutboundMessageSender *-- OutboundMessageSelectorInterface
    OutboundMessageSender *-- WireMessageEncoderInterface
    OutboundMessageSender *-- ActiveTransmissionFactoryInterface
    OutboundMessageSender o-- ActiveTransmissionInterface
```

#### Interfaces

##### Sender C++ contract
The sender requires non-null selector, encoder, and factory dependencies; the active transmission
factory receives the selected message and sender-owned encoder.

```cpp
class OutboundMessageSender final {
public:
    OutboundMessageSender(std::unique_ptr<OutboundMessageSelectorInterface> selector,
                          std::unique_ptr<WireMessageEncoderInterface> encoder,
                          std::unique_ptr<ActiveTransmissionFactoryInterface> make_transmission);
    ~OutboundMessageSender();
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
```

##### Selector contract
The sender forwards admission, call lifecycle, and credit operations through the
[selector interface contract](#selector-interface-contract) , without exposing selector state to
EventLoop.

#### Behavior

##### Admission before transmission
EventLoop drains the eventfd when reported ready and admits queued messages until the outbound queue
is empty or a terminal error is stored.

##### Outbound queue admission sketch
Queued messages move into the selector before transmission begins.

```cpp
void EventLoop::admit_outbound_messages(bool notification_ready) {
    if (notification_ready) drain_outbound_notification_until_would_block();
    OutboundMessage message;
    while (!has_terminal_error() && outbound_queue_.try_dequeue(message)) {
        outbound_sender_.admit(std::move(message));
    }
}
```

##### Select and write until blocked
The sender tries a newly selected transmission immediately, resumes an existing transmission only on
writable readiness, completes one frame before selecting another, and has no separate per-dispatch
byte budget.

##### Sender write loop
The sender retains a would-block transmission and releases it before encoding the next selected
message.

```cpp
void OutboundMessageSender::write_until_would_block(bool socket_writable) {
    bool may_write = socket_writable;
    while (true) {
        if (!active_transmission_) {
            auto selected = selector_->next();
            if (!selected) return;
            active_transmission_ = make_transmission_->create(std::move(*selected), *encoder_);
            if (!active_transmission_) throw std::logic_error("active-transmission factory returned null");
            may_write = true;
        }
        if (!may_write) return;
        if (active_transmission_->continue_write() == WriteStatus::WouldBlock) return;
        active_transmission_.reset();
        may_write = true;
    }
}
```

#### Cross-cutting concepts and decisions

##### Encoded frame lifetime
The [EncodedTransmission ownership contract](#class-encodedtransmission) ties the derived frame view
to the retained builder; the sender destroys each completed transmission before asking the encoder
to reuse its builder.

##### Writable readiness
`has_pending_write()` is true only while a selected transmission still has bytes to write; queued
but unselected work is tried immediately and does not by itself request writable interest.

#### Quality and risks

##### Outbound error boundary
Encoding, conversion, slicing, factory, and non-would-block socket failures propagate to EventLoop,
which stores the first terminal `ErrorInfo` and stops ordinary socket work.

##### Null factory result
A null active-transmission result is an internal error; the
[factory contract](#null-result-handling) defines this terminal failure and the selected message is
not retried.

##### Sender verification
Sender tests verify would-block retention and resumption, no next selection before completion,
null-factory terminal failure, and retention of encoded frame views and their batch owner;
encoder tests cover reuse after owner release and the live-owner assertion.

### Class: OutboundMessageSelectorInterface

#### Context and goals

##### Selector seam
The interface separates sender transmission from the concrete selector's admission policy and
per-call scheduling.

#### Constraints and strategy

##### One-message selection
The selector returns one selected outbound variant at a time, with the stream ID carried by every
alternative.

#### Structure

##### Sender and selector relationship
`OutboundMessageSender` owns the interface and delegates message selection and call-state operations
through it.

```mermaid
classDiagram
    class OutboundMessageSender
    class OutboundMessageSelectorInterface
    OutboundMessageSender *-- OutboundMessageSelectorInterface
```

#### Interfaces

##### Selector operations
The production selector implements registration, admission, credit, one-message selection, and
retirement operations.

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

#### Behavior

##### Selected value handoff
The sender passes the selected value and reusable encoder to the active-transmission factory, and
requests another selection only after the current transmission completes.

#### Cross-cutting concepts and decisions

##### Selector authority
Admission, scheduling, and per-call state are authoritative in the
[outbound selector design](event_loop_outbound_selector_design.md#class-outboundmessageselector) .

#### Quality and risks

##### Mock boundary
Sender tests inject a mock selector and verify that a would-block transmission resumes before
another selector call.

### Class: WireMessageEncoderInterface

#### Context and goals

##### Encoder substitution
The interface lets `ActiveTransmission` request encoding while tests replace the production encoder
at the sender boundary.

#### Constraints and strategy

##### Shared transmission result
Encoding returns a shared `EncodedTransmission` so the active transmission retains inline-buffer
owners and the builder backing the serialized frame.

#### Structure

##### Encoder implementation
`WireMessageEncoder` implements this interface and shares ownership of the reusable FlatBuffer
builder with the current encoded result.

```mermaid
classDiagram
    class WireMessageEncoderInterface
    class WireMessageEncoder
    WireMessageEncoder ..|> WireMessageEncoderInterface
```

#### Interfaces

##### Encode operation
The encoder consumes one selected message and returns the owners and byte views needed to write its
frame.

```cpp
class WireMessageEncoderInterface {
public:
    virtual ~WireMessageEncoderInterface() = default;
    virtual std::shared_ptr<const EncodedTransmission> encode(SelectedOutbound&& message) = 0;
};
```

#### Behavior

##### Encode-once handoff
`ActiveTransmission` invokes the interface once during construction and retains the returned shared
pointer until completion or abort.

#### Cross-cutting concepts and decisions

##### Builder reuse guard
The [WireMessageEncoder contract](#class-wiremessageencoder) owns the weak-reference guard that
prevents reuse while a transmission is live.

#### Quality and risks

##### Live view invariant
Encoding while a previous transmission remains shared triggers `EXASOL_UDF_ASSERT_ALWAYS` before the
builder is reused.

### Class: WireMessageEncoder

#### Context and goals

##### Reusable frame encoding
The encoder shares ownership of one `FlatBufferBuilder` with each live encoded result and reuses its
allocation across messages only after the previous result expires.

#### Constraints and strategy

##### Builder clear behavior
The concrete encoder calls `Clear()` before the next frame; in pinned FlatBuffers 25.2.10 this
resets builder state without deallocating the backing buffer, while `Reset()` also deallocates it
([pinned
implementation](https://github.com/google/flatbuffers/blob/v25.2.10/include/flatbuffers/flatbuffer_builder.h#L2442-L2468)).

#### Structure

##### Builder and guard state
The encoder shares ownership of the builder and keeps a weak reference to its latest
`EncodedTransmission`; a larger frame may grow capacity that later messages reuse.

```mermaid
classDiagram
    class WireMessageEncoder
    class FlatBufferBuilder
    class EncodedTransmission
    WireMessageEncoder o-- FlatBufferBuilder : shared owner
    WireMessageEncoder ..> EncodedTransmission : weak guard
```

#### Interfaces

##### Concrete encoder contract
The concrete encoder shares one builder with its current encoded result and keeps a weak reference to
that result; it implements the interface used by `ActiveTransmission` .

```cpp
class WireMessageEncoder final : public WireMessageEncoderInterface {
public:
    std::shared_ptr<const EncodedTransmission> encode(SelectedOutbound&& message) override;
private:
    std::shared_ptr<flatbuffers::FlatBufferBuilder> frame_builder_{
        std::make_shared<flatbuffers::FlatBufferBuilder>()};
    std::weak_ptr<const EncodedTransmission> last_encoded_transmission_;
};
```

##### Builder reuse sketch
The weak reference detects a live prior result, while `EncodedTransmission` retains a private shared
owner of the builder backing its serialized-frame view.

```cpp
std::shared_ptr<const EncodedTransmission> WireMessageEncoder::encode(SelectedOutbound&& message) {
    EXASOL_UDF_ASSERT_ALWAYS(last_encoded_transmission_.expired());
    frame_builder_->Clear();
    /* Build the frame using *frame_builder_; move the selected batch into
       inline_buffer_owner and derive all inline-buffer views from that batch. */
    auto encoded = std::make_shared<EncodedTransmission>(
        frame_builder_, std::move(inline_buffer_owner), std::move(inline_buffers));
    last_encoded_transmission_ = encoded;
    return encoded;
}
```

#### Behavior

##### Builder reuse order
The weak guard permits the next `Clear()` only after every shared owner of the previous
`EncodedTransmission` expires; `ActiveTransmission` releases its owner after completion or abort.

#### Cross-cutting concepts and decisions

##### Serialized frame ownership
`EncodedTransmission::serialized_frame()` derives bytes from the shared builder; the result's private
builder owner keeps those bytes allocated, and the weak reference prevents mutation while the result
is live.

#### Quality and risks

##### Assertion failure mode
A live previous transmission is a programmer invariant violation that prints a stack trace and
aborts rather than entering EventLoop's terminal-error path.

### Class: ActiveTransmissionFactoryInterface

#### Context and goals

##### Transmission construction boundary
The factory creates an active transmission for one selected message and supplies the sender's
reusable encoder.

#### Constraints and strategy

##### Socket independence
The abstract factory does not own the socket; the production factory binds a borrowed socket
reference.

#### Structure

##### Factory implementation relationship
`SocketActiveTransmissionFactory` implements the factory interface and creates concrete
`ActiveTransmission` objects.

```mermaid
classDiagram
    class ActiveTransmissionFactoryInterface
    class SocketActiveTransmissionFactory
    class ActiveTransmission
    SocketActiveTransmissionFactory ..|> ActiveTransmissionFactoryInterface
    SocketActiveTransmissionFactory ..> ActiveTransmission : creates
```

#### Interfaces

##### Factory operation
The factory receives the selected message and encoder, then transfers both to the concrete
transmission constructor.

```cpp
class ActiveTransmissionFactoryInterface {
public:
    virtual ~ActiveTransmissionFactoryInterface() = default;
    virtual std::unique_ptr<ActiveTransmissionInterface> create(
        SelectedOutbound&& message, WireMessageEncoderInterface& encoder) = 0;
};
```

#### Behavior

##### Successful creation
A successful factory call transfers the selected message to `ActiveTransmission` , which encodes
during construction.

#### Cross-cutting concepts and decisions

##### Borrowed socket lifetime
EventLoop outlives the factory and every transmission it creates, keeping the factory's socket
reference valid.

#### Quality and risks

##### Null result handling
The sender treats a null factory result as an internal terminal failure.

### Class: SocketActiveTransmissionFactory

#### Context and goals

##### Socket-bound creation
The production factory binds the EventLoop socket to each created transmission.

#### Constraints and strategy

##### Non-owning socket reference
The factory borrows `socket::Socket&` ; it does not extend socket lifetime.

#### Structure

##### Factory member
The factory owns only a reference to the EventLoop socket.

```mermaid
classDiagram
    class SocketActiveTransmissionFactory
    class Socket
    SocketActiveTransmissionFactory ..> Socket : borrowed
```

#### Interfaces

##### Socket factory declaration
The concrete factory passes its borrowed socket and the sender's encoder to `ActiveTransmission` .

```cpp
class SocketActiveTransmissionFactory final : public ActiveTransmissionFactoryInterface {
public:
    explicit SocketActiveTransmissionFactory(socket::Socket& socket) : socket_(socket) {}
    std::unique_ptr<ActiveTransmissionInterface> create(
        SelectedOutbound&& message, WireMessageEncoderInterface& encoder) override;
private:
    socket::Socket& socket_;
};
```

#### Behavior

##### Transmission binding
The created transmission uses the same socket for all segments of its selected message.

#### Cross-cutting concepts and decisions

##### Parent lifetime
Every created transmission remains within the EventLoop socket's lifetime.

#### Quality and risks

##### Socket validity
Destroying the socket before its factory or active transmissions would invalidate the borrowed
reference, so EventLoop retains it through scheduler deregistration.

### Class: ActiveTransmissionInterface

#### Context and goals

##### Partial-write contract
The interface reports whether one encoded message is complete or blocked on the socket and
propagates other socket failures.

#### Constraints and strategy

##### Retry behavior
`EAGAIN` and `EWOULDBLOCK` become `WouldBlock` with progress retained, while `EINTR` is retried by
the socket operation.

#### Structure

##### Concrete transmission
`ActiveTransmission` implements the interface and owns its encoded result, borrowed socket, and
segment progress.

```mermaid
classDiagram
    class ActiveTransmissionInterface
    class ActiveTransmission
    ActiveTransmission ..|> ActiveTransmissionInterface
```

#### Interfaces

##### Continue-write operation
The active transmission exposes one operation that continues writing its current encoded message.

```cpp
class ActiveTransmissionInterface {
public:
    virtual ~ActiveTransmissionInterface() = default;
    virtual WriteStatus continue_write() = 0;
};
```

#### Behavior

##### Resume a blocked write
A `WouldBlock` result retains the same segment index and byte offset for a later writable event.

#### Cross-cutting concepts and decisions

##### One active frame
The sender keeps at most one active transmission and completes it before selecting another message.

#### Quality and risks

##### Socket failure propagation
Non-would-block socket errors throw to EventLoop's outbound error boundary.

##### Active transmission verification
Active-transmission tests verify one encode per construction and retention of the const encoded owner,
derived frame view, and optional batch owner while writes are pending.

### Class: ActiveTransmission

#### Context and goals

##### Message write progress
`ActiveTransmission` calls the reusable encoder during construction and writes the returned frame
and inline buffers in order.

#### Constraints and strategy

##### Encoded view lifetime
The transmission retains the [EncodedTransmission](#class-encodedtransmission), which owns the
optional record-batch wrapper backing all inline-buffer spans and a private shared builder owner for
its serialized-frame view.

#### Structure

##### Transmission members
The transmission owns a const shared encoded result, prepares its four-byte little-endian frame
length prefix once, borrows the EventLoop socket, and tracks segment index and byte offset.

```mermaid
classDiagram
    class ActiveTransmission
    class EncodedTransmission
    class FrameLengthPrefix {
        +array~byte, 4~ bytes
    }
    class Socket
    class WireMessageEncoderInterface
    ActiveTransmission *-- EncodedTransmission
    ActiveTransmission *-- FrameLengthPrefix : four-byte little-endian
    ActiveTransmission ..> Socket : borrowed
    ActiveTransmission ..> WireMessageEncoderInterface : encodes
```

#### Interfaces

##### Concrete construction
The constructor encodes the selected message once, asserts that the encoder returns a non-null
result, and derives the wire prefix from the serialized frame size. The prefix is retained separately
so partial writes can resume without changing `EncodedTransmission`.

```cpp
class ActiveTransmission final : public ActiveTransmissionInterface {
public:
    ActiveTransmission(socket::Socket& socket, WireMessageEncoderInterface& encoder,
                       SelectedOutbound&& message)
        : encoded_(encoder.encode(std::move(message))), socket_(socket) {
        EXASOL_UDF_ASSERT_ALWAYS(encoded_ != nullptr);
        frame_length_prefix_ = encode_little_endian_32(encoded_->serialized_frame().size());
    }
    WriteStatus continue_write() override;
private:
    std::shared_ptr<const EncodedTransmission> encoded_;
    std::array<std::byte, 4> frame_length_prefix_{};
    socket::Socket& socket_;
    std::size_t segment_index_{};
    std::size_t byte_offset_{};
};
```

#### Behavior

##### Segmented transmission
The transmission writes its prefix, `encoded_->serialized_frame()`, and
`encoded_->inline_buffers()` in sequence, retaining partial progress on backpressure.

#### Cross-cutting concepts and decisions

##### Inline-buffer ownership
The const encoded result retains one optional `RecordBatchWrapper` for all inline-buffer spans while
its read-only span vector describes each buffer; control-only results have no batch owner. Its
serialized-frame accessor derives a read-only span from the buffer retained by its private shared
builder owner.

#### Quality and risks

##### Abort cleanup
On completion or connection abort, destroying the transmission releases its `EncodedTransmission`
owner; the builder remains alive until the last encoded-result owner is released.

### Class: EncodedTransmission

#### Context and goals

##### Encoded bytes and owners
`EncodedTransmission` is immutable after construction. It owns the record-batch wrappers and a
private shared owner of the frame builder; its const accessors expose read-only inline-buffer views
and derive the serialized-frame view from that builder. `ActiveTransmission` owns the four-byte
little-endian frame-length prefix.

#### Constraints and strategy

##### Frame length scope
The four-byte prefix carries only the serialized FlatBuffer frame length; trailing inline buffers
are transmitted as later segments. The [low-level framing
rule](../../protocol/low_level/protocol.md#message-layering) defines the prefix as a little-endian
`uint32`; the [data-stream buffer transfer rule](../../protocol/low_level/data_stream.md#buffer-transfer)
defines the following inline-buffer bytes.

#### Structure

##### Transmission data
The value owns one optional record-batch wrapper and the builder's shared lifetime. Its read-only
accessor exposes the inline-buffer spans backed by that wrapper, and the serialized-frame accessor
derives the builder's bytes; it stores neither a frame span nor the wire prefix.

```mermaid
classDiagram
    class RecordBatchWrapper
    class FlatBufferBuilder
    class EncodedTransmission {
        -shared_ptr~FlatBufferBuilder~ frame_builder_owner_
        -optional~RecordBatchWrapper~ inline_buffer_owner_
    }
    EncodedTransmission "1" *-- "0..1" RecordBatchWrapper : inline buffer owner
    EncodedTransmission o-- FlatBufferBuilder : private shared owner
    EncodedTransmission ..> FlatBufferBuilder : serialized frame view
```

#### Interfaces

##### Encoded result declaration
The constructor accepts the builder owner, an optional record-batch wrapper, and the corresponding
inline-buffer views. The wrapper retains all backing memory for those views; control-only results use
`std::nullopt`. Every member is private, and consumers cannot inspect or retrieve either owner.

```cpp
class EncodedTransmission {
public:
    EncodedTransmission(
        std::shared_ptr<flatbuffers::FlatBufferBuilder> frame_builder_owner,
        std::optional<RecordBatchWrapper> inline_buffer_owner,
        std::vector<std::span<const std::byte>> inline_buffers)
        : frame_builder_owner_(std::move(frame_builder_owner)),
          inline_buffer_owner_(std::move(inline_buffer_owner)),
          inline_buffers_(std::move(inline_buffers)) {}

    [[nodiscard]] std::span<const std::byte> serialized_frame() const {
        return {reinterpret_cast<const std::byte*>(frame_builder_owner_->GetBufferPointer()),
                frame_builder_owner_->GetSize()};
    }
    [[nodiscard]] const std::vector<std::span<const std::byte>>& inline_buffers() const {
        return inline_buffers_;
    }

private:
    std::shared_ptr<flatbuffers::FlatBufferBuilder> frame_builder_owner_;
    std::optional<RecordBatchWrapper> inline_buffer_owner_;
    std::vector<std::span<const std::byte>> inline_buffers_;
};
```

#### Behavior

##### Segment ordering
`ActiveTransmission` writes its length prefix, the derived frame view, and inline buffers in wire
order.

#### Cross-cutting concepts and decisions

##### Owner and view alignment
Inline-buffer spans are backed by the private optional `inline_buffer_owner_`, and the serialized-frame
view is derived from `frame_builder_owner_`. The encoder's weak reference prevents reuse while the
result is live.

#### Quality and risks

##### Shared lifetime guard
The immutable shared result keeps the builder and optional record-batch wrapper alive until the last
owner is destroyed; the encoder's weak reference prevents builder reuse until that same point.

## Interfaces

### Selected outbound value declarations
Every selected alternative carries its stream ID, including the per-call queue's ID on
`RecordBatchSlice` .

```cpp
struct RecordBatchSlice {
    std::uint64_t stream_id;
    RecordBatchWrapper record_batch;
    bool is_end_of_group;
};
using SelectedOutbound = std::variant<ControlMessage, CallMessage, RecordBatchSlice>;
enum class WriteStatus { Complete, WouldBlock };
```

### Selected-message type authority
The selector specification owns scheduling and per-call state, and this file owns the
[selector interface contract](#selector-interface-contract) and sender transmission boundary.

### Selector interface contract
The sender-facing declaration is authoritative in the [selector interface subsection](#selector-operations), which defines registration, admission, peer-credit updates, one-message selection, and retirement.

### Enqueue an outbound builder
The sequence shows Context moving an accepted builder through the outbound queue, EventLoop, sender,
and selector.

![Enqueue an outbound builder](diagrams/event_loop_outbound_enqueue_sequence.svg)

[Mermaid source](diagrams/event_loop_outbound_enqueue_sequence.mmd)

### Write and transmit an outbound message
The sequence shows selection, factory creation, encoding during active-transmission construction,
and the transmission handoff; the factory binds the socket to the active transmission.

![Write and transmit an outbound message](diagrams/event_loop_outbound_sender_sequence.svg)

[Mermaid source](diagrams/event_loop_outbound_sender_sequence.mmd)

## Behavior

### EventLoop outbound failure conversion
EventLoop stores the first non-would-block outbound failure as `ErrorInfo` and stops ordinary socket
work.

#### Outbound dispatch error sketch
The sender propagates non-would-block failures to this boundary.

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

### Frame builder lifetime
The sender destroys each active transmission before reusing the encoder; the encoder's weak
reference detects any additional shared owner that keeps the derived frame view's builder unchanged.

## Quality and risks

### Failed selected message
A selected message is not retried after encoding or factory failure because the connection becomes
terminal; unselected controls, batches, and active owners are released when the loop stops.
