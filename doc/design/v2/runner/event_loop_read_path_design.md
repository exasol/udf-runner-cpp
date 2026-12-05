# EventLoop Read Path Design

This document describes socket reception, frame decoding, inline-buffer ownership, and inbound call handling. Shared
EventLoop state and readiness orchestration are described in the [design overview](event_loop_design_overview.md). The
low-level protocol and data-stream rules linked there remain authoritative for wire behavior.

## EventLoop inbound dispatch

The overview calls these helpers when the socket is readable or hung up. Inbound messages are processed one at a time
before the event loop asks the receiver for another:

`receive_inbound_until_block_or_terminal()` handles one message at a time so call registration, credit updates, and
retirement happen before the next received message is processed:

```cpp
void EventLoop::receive_inbound_until_block_or_terminal() {
    bool read_complete = false;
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
            case InboundReceiveResult::Status::Failed:
                store_first_error(*result.error);
                read_complete = true;
                break;
        }
    }
}
```

`process_inbound_message()` owns the per-message validation and state changes. It registers a new opening call before
applying that message's peer credit, retires a closing call before publishing it, and stores the first terminal error
when validation fails:

```cpp
void EventLoop::process_inbound_message(InboundMessage message) {
    if (!validate_stream_and_call_order(message)) {
        store_first_error(validation_error());
        return;
    }
    if (message.is_new_open_call()) selector_.register_call(message.stream_id());
    std::optional<std::uint32_t> allowance;
    if (!message.is_close_call()) {
        allowance = apply_verified_peer_credit_if_present(message);
    }
    if (message.is_close_call()) selector_.retire_call(message.stream_id());
    if (message.is_close_connection()) peer_close_received_ = true;
    publish_inbound(std::move(message), allowance);
}
```

## Inbound receive components

![EventLoop receiving components](event_loop_receiving_components.svg)

[Mermaid source](event_loop_receiving_components.mmd)

### Component responsibilities and interfaces

`InboundMessageReceiver` owns the factory and at most one active per-message reader. The socket remains owned by
`EventLoop` and is passed by reference. `InboundMessageReceiver` does not read frame or inline-buffer bytes; it creates
the reader on demand, forwards `receive_next()`, and drops the reader after a complete message or a terminal result:

```cpp
struct InlineBufferPlan {
    std::vector<std::size_t> sizes; // Wire order; derived from verified frame metadata.
};

struct DecodedFramePlan {
    std::shared_ptr<const protocol::DecodedFrame> frame;
    InlineBufferPlan inline_buffers;
};

class Allocator;
class MessageBufferReleaser;
namespace arrow {
class Buffer;
}

class ReceivedInlineBuffers final {
public:
    // Empty for global-lifetime allocators or when the collection has no buffers.
    explicit ReceivedInlineBuffers(std::shared_ptr<MessageBufferReleaser> allocator_lifetime = {});
    ~ReceivedInlineBuffers(); // Defined where arrow::Buffer is complete.

    ReceivedInlineBuffers(const ReceivedInlineBuffers&) = delete;
    ReceivedInlineBuffers& operator=(const ReceivedInlineBuffers&) = delete;
    ReceivedInlineBuffers(ReceivedInlineBuffers&&) noexcept;
    ReceivedInlineBuffers& operator=(ReceivedInlineBuffers&&) noexcept;

    void push_back(std::unique_ptr<arrow::Buffer>&& buffer);
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] const arrow::Buffer& operator[](std::size_t index) const;

private:
    // Declared first so buffers are destroyed before their allocator lifetime owner.
    std::shared_ptr<MessageBufferReleaser> allocator_lifetime_;
    std::vector<std::unique_ptr<arrow::Buffer>> buffers_; // Wire order; one message allocator.
};

struct InboundReceiveResult {
    enum class Status { MessageReady, WouldBlock, PeerClosed, Failed };
    Status status;
    std::optional<InboundMessage> message; // Set only for MessageReady.
    std::optional<ErrorInfo> error;        // Set only for Failed.
};

struct FrameDecodeResult {
    std::optional<DecodedFramePlan> plan; // Empty if frame verification or metadata validation failed.
    std::optional<ErrorInfo> error;
};

struct MessageDecodeResult {
    std::optional<InboundMessage> message; // Empty if typed message construction failed.
    std::optional<ErrorInfo> error;
};

class WireMessageDecoder final {
public:
    [[nodiscard]] FrameDecodeResult decode_frame(
        std::shared_ptr<const std::uint8_t> bytes, std::size_t size) const;
    [[nodiscard]] MessageDecodeResult make_message(
        std::shared_ptr<const protocol::DecodedFrame> frame, ReceivedInlineBuffers buffers) const;
};

struct FrameBufferDeleter {
    // Always retained so frame storage is returned through Free, including for global allocators.
    std::shared_ptr<MessageBufferReleaser> releaser;
    std::int64_t size;
    std::int64_t alignment;

    void operator()(std::uint8_t* bytes) const {
        releaser->Free(bytes, size, alignment);
    }
};

namespace protocol {
class DecodedFrame {
public:
    // Takes ownership of verified frame storage without copying it.
    [[nodiscard]] static std::shared_ptr<const DecodedFrame> decode(
        std::shared_ptr<const std::uint8_t> bytes, std::size_t size);

    // Existing callers may use this overload; it copies the supplied bytes.
    [[nodiscard]] static std::shared_ptr<const DecodedFrame> decode(
        std::span<const std::uint8_t> bytes);

    [[nodiscard]] const Frame& frame() const {
        return *GetFrame(bytes_.get());
    }

private:
    DecodedFrame(std::shared_ptr<const std::uint8_t> bytes, std::size_t size);
    std::shared_ptr<const std::uint8_t> bytes_;
    std::size_t size_;
};
} // namespace protocol

struct MessageAllocatorLease {
    std::shared_ptr<Allocator> allocator;
    bool allocator_has_global_lifetime;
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
    WireMessageDecoder decoder_;
    IncrementalReceiverFactory receiver_factory_;
    std::unique_ptr<IncrementalReceiverInterface> current_message_receiver_;
};
```

The factory creates one `IncrementalReceiver` at the start of each message, before any bytes are consumed. The
production factory acquires one allocator and reads the pool's global-lifetime policy, then injects both as a
`MessageAllocatorLease`. A test can inject a mock `IncrementalReceiverInterface` without constructing the concrete
reader. A `WouldBlock` result retains the same reader and its partial input; a completed message or terminal result
drops it. The next call creates a fresh reader. Member declaration order keeps the decoder alive until after the
active reader is destroyed.

The factory's production construction is:

```cpp
std::unique_ptr<IncrementalReceiverInterface> make_incremental_receiver(
    AllocatorPool& pool, WireMessageDecoder& decoder) {
    MessageAllocatorLease allocator{pool.acquire(), pool.allocators_have_global_lifetime()};
    return std::make_unique<IncrementalReceiver>(std::move(allocator), decoder);
}
```

`InboundMessageReceiver::receive_next()` contains no socket reads. It only creates, invokes, and retires the per-message
reader:

```cpp
InboundReceiveResult InboundMessageReceiver::receive_next(socket::Socket& socket) {
    if (!current_message_receiver_) {
        current_message_receiver_ = receiver_factory_(allocator_pool_, decoder_);
    }

    auto result = current_message_receiver_->receive_next(socket);
    if (result.status != InboundReceiveResult::Status::WouldBlock) {
        current_message_receiver_.reset();
    }
    return result;
}
```

The concrete `IncrementalReceiver` owns the complete socket-read state for one message. It reads the 4-byte length
prefix and frame, asks `WireMessageDecoder` to verify the frame and derive the inline-buffer plan, reads every planned
inline buffer, then asks the decoder to construct the typed `InboundMessage`:

```cpp
class IncrementalReceiver final : public IncrementalReceiverInterface {
public:
    IncrementalReceiver(MessageAllocatorLease allocator, WireMessageDecoder& decoder);
    [[nodiscard]] InboundReceiveResult receive_next(socket::Socket& socket) override;

private:
    enum class Stage { LengthPrefix, Frame, InlineBuffers };
    MessageAllocatorLease allocator_; // One allocator acquired by the factory for this message.
    WireMessageDecoder& decoder_;   // Borrowed; InboundMessageReceiver outlives this reader.
    Stage stage_{Stage::LengthPrefix};
    std::array<std::uint8_t, 4> length_prefix_;
    std::size_t prefix_bytes_read_{};
    std::shared_ptr<std::uint8_t> frame_bytes_; // Mutable until the complete frame is decoded.
    std::size_t frame_size_{};
    std::size_t frame_bytes_read_{};
    std::shared_ptr<const protocol::DecodedFrame> decoded_frame_;
    InlineBufferPlan inline_buffer_plan_; // Private; never passed back to InboundMessageReceiver.
    std::size_t inline_buffer_index_{};
    std::size_t inline_buffer_bytes_read_{};
    std::unique_ptr<ReceivedInlineBuffers> pending_inline_buffers_;
};
```

The 4-byte length prefix uses fixed-size reader storage. Once the full prefix is available, the reader validates that the
frame length is positive and within the protocol limit (2 GiB), then allocates exactly that many bytes through the
message allocator's `arrow::MemoryPool` interface. It wraps the allocation in a shared pointer whose deleter retains
the allocator as a `MessageBufferReleaser` and calls `Free` with the original size and alignment. The ownership-taking
`DecodedFrame::decode()` overload verifies the FlatBuffer and retains the shared storage without copying; the span
overload remains available for callers that need copy semantics.

```cpp
void IncrementalReceiver::allocate_frame(std::size_t size) {
    constexpr auto alignment = alignof(std::max_align_t);
    auto* bytes = static_cast<std::uint8_t*>(allocator_.allocator->Allocate(
        static_cast<std::int64_t>(size), alignment));
    frame_bytes_ = std::shared_ptr<std::uint8_t>(
        bytes, FrameBufferDeleter{allocator_.allocator, static_cast<std::int64_t>(size), alignment});
    frame_size_ = size;
}
```

The frame buffer and decoded frame share this ownership. A `WouldBlock` retains the allocation and read offset in the
active reader. On a read, verification, or later message-construction failure, the last owner releases the allocation
exactly once. On success, the decoded frame keeps the frame bytes alive for as long as its FlatBuffer views are used.

`initialize_inline_buffers()` creates the collection once; the collection retains the allocator only when it has
buffers and the allocator does not have global lifetime:

```cpp
IncrementalReceiver::IncrementalReceiver(MessageAllocatorLease allocator, WireMessageDecoder& decoder)
    : allocator_(std::move(allocator)), decoder_(decoder) {}

void IncrementalReceiver::initialize_inline_buffers() {
    std::shared_ptr<MessageBufferReleaser> allocator_lifetime;
    if (!inline_buffer_plan_.sizes.empty() && !allocator_.allocator_has_global_lifetime) {
        allocator_lifetime = allocator_.allocator;
    }
    pending_inline_buffers_ =
        std::make_unique<ReceivedInlineBuffers>(std::move(allocator_lifetime));
}
```

`IncrementalReceiver::receive_next()` advances through the full message and keeps all state inside the reader. Its
frame-complete transition stores the decoder's frame and plan privately; its final transition constructs the typed
message:

```cpp
InboundReceiveResult IncrementalReceiver::receive_next(socket::Socket& socket) {
    while (true) {
        if (stage_ == Stage::LengthPrefix) {
            if (auto result = read_length_prefix(socket)) return *result;
            stage_ = Stage::Frame;
        } else if (stage_ == Stage::Frame) {
            if (auto result = read_frame(socket)) return *result;
            auto decoded = decoder_.decode_frame(frame_bytes_, frame_size_);
            if (!decoded.plan) return failed(std::move(decoded.error));
            decoded_frame_ = std::move(decoded.plan->frame);
            inline_buffer_plan_ = std::move(decoded.plan->inline_buffers);
            initialize_inline_buffers();
            stage_ = Stage::InlineBuffers;
        } else {
            if (auto result = read_inline_buffers(socket)) return *result;
            auto decoded = decoder_.make_message(std::move(decoded_frame_),
                                                 std::move(*pending_inline_buffers_));
            if (!decoded.message) return failed(std::move(decoded.error));
            return message_ready(std::move(*decoded.message));
        }
    }
}
```

The read helpers return `WouldBlock` while retaining progress and return `PeerClosed` or `Failed` according to the
message boundary. `decode_frame()` validates the FlatBuffer structure, supported buffer transport, buffer count and
lengths, and total message size before any inline allocation. An empty plan makes `read_inline_buffers()` complete
immediately, then proceeds to message construction.

Each concrete reader receives one allocator lease from the factory. It uses that allocator through its
`arrow::MemoryPool` interface for both the frame body and all inline buffers. The frame's custom deleter always keeps
one shared `MessageBufferReleaser`, including when the allocator has global lifetime, because the frame allocation
must be returned through `Free`. Inline buffers are stored in wire order in `ReceivedInlineBuffers`; the collection
keeps one optional shared releaser for a non-global allocator, with its owner member declared before the buffer vector
so buffers are destroyed first. On completion, the decoded frame and collection move into the typed inbound message.
On failure, their owners release the allocated frame and any partial inline buffers. Empty-buffer messages need no
collection-level owner. `arrow::Buffer` remains internal and does not appear in public Context or Call interfaces; see the
[allocator-pool lifetime policy](allocator_pool_design.md#allocator-interfaces-and-buffer-release).

The per-message reader reports `PeerClosed` only when EOF occurs before any prefix byte. EOF mid-prefix, mid-frame, or
before all planned inline buffers arrive is `Failed`. It retries `EINTR`, returns `WouldBlock` for `EAGAIN` or
`EWOULDBLOCK`, and returns `MessageReady` only after `make_message()` succeeds. It does not validate call ordering or
change call state. `InboundMessageReceiver` performs no socket I/O; `WireMessageDecoder` performs no socket I/O; the
reader coordinates both operations for exactly one message.

## IncrementalReceiver message sequence

The [IncrementalReceiver message sequence](event_loop_incremental_receiver_sequence.mmd) details the successful read and
decode path for one wire message. It starts with an active reader; reader creation, `WouldBlock` retention, and terminal
results are shown in the common inbound sequence.

![IncrementalReceiver reads one message](event_loop_incremental_receiver_sequence.svg)

## Inbound call sequences

The [common inbound lifecycle and handoff sequence](event_loop_receive_common_sequence.mmd) shows the
`InboundMessageReceiver` creating a reader through its factory when a message starts, retaining the reader across
`WouldBlock`, and dropping it after completion or a terminal result. It also shows shared stream and call-order
validation before a message enters one of the call-specific flows.

![Common inbound lifecycle and validation handoff](event_loop_receive_common_sequence.svg)

The following sequences start after successful validation and show opening-call registration, credit for an active
call, and call retirement:

**Receive an opening call** ([Mermaid source](event_loop_receive_open_call_sequence.mmd)) registers the call before
applying any credit carried by the opening message.

![Receive an opening call](event_loop_receive_open_call_sequence.svg)

**Receive a message for an active call** ([Mermaid source](event_loop_receive_call_message_sequence.mmd)) applies
verified peer credit before publishing the message to Context.

![Receive a message for an active call](event_loop_receive_call_message_sequence.svg)

**Receive a closing call** ([Mermaid source](event_loop_receive_close_call_sequence.mmd)) retires the call before
publishing its close message and ignores later credit for that retired ID.

![Receive a closing call](event_loop_receive_close_call_sequence.svg)

## Closing a peer call

A verified peer `CloseCall` makes the selector retire that call's state, dropping its unsent controls and batches.
Later credit for the retired ID is ignored and does not recreate the state.
