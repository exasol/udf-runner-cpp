# EventLoop Read Path Design

This document describes socket reception, frame decoding, inline-buffer ownership, and inbound call handling. Shared
EventLoop state and readiness orchestration are described in the [design overview](event_loop_design_overview.md). The
low-level protocol and data-stream rules linked there remain authoritative for wire behavior.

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

## EventLoop inbound dispatch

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
    enum class Status { MessageReady, WouldBlock, PeerClosed };
    Status status;
    std::optional<InboundMessage> message; // Set only for MessageReady.
};

class WireMessageDecoder final {
public:
    // Throws ProtocolError when verification or metadata validation fails.
    [[nodiscard]] DecodedFramePlan decode_frame(
        std::shared_ptr<const std::uint8_t> bytes, std::size_t size) const;
    // Throws ProtocolError when typed message construction fails.
    [[nodiscard]] InboundMessage make_message(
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

    try {
        auto result = current_message_receiver_->receive_next(socket);
        if (result.status != InboundReceiveResult::Status::WouldBlock) {
            current_message_receiver_.reset();
        }
        return result;
    } catch (...) {
        current_message_receiver_.reset(); // Release partial frame and inline buffers, then preserve the exception.
        throw;
    }
}
```

The `IncrementalReceiver` owns only high-level stage state for one message. `IncrementalFrameReader` owns the 4-byte
length prefix, its partial-read progress, frame-size validation, frame allocation and body-read progress, and frame
decoding. `IncrementalInlineBufferReader` owns the decoded frame plan, Arrow buffers, partial buffer-read progress,
and typed message construction. Both readers call the stateless `WireMessageDecoder` when their input is complete:

```cpp
enum class IncrementalReadStatus { Complete, WouldBlock };
enum class FrameReadStatus { Complete, WouldBlock, PeerClosed };

struct FrameReadResult {
    FrameReadStatus status;
    std::optional<DecodedFramePlan> plan; // Set only for Complete.
};

struct InlineBufferReadResult {
    IncrementalReadStatus status;
    std::optional<InboundMessage> message; // Set only for Complete.
};

class IncrementalFrameReader final {
public:
    IncrementalFrameReader(MessageAllocatorLease allocator, WireMessageDecoder& decoder);
    [[nodiscard]] FrameReadResult read_next(socket::Socket& socket);

private:
    enum class PrefixReadStatus { Complete, WouldBlock, PeerClosed };
    [[nodiscard]] PrefixReadStatus read_length_prefix(socket::Socket& socket);
    [[nodiscard]] std::shared_ptr<std::uint8_t> allocate_frame_storage(std::size_t frame_size) const;

    MessageAllocatorLease allocator_;
    WireMessageDecoder& decoder_; // Borrowed from InboundMessageReceiver.
    std::array<std::uint8_t, 4> length_prefix_{};
    std::size_t prefix_bytes_read_{};
    std::size_t frame_size_{}; // Zero until the complete prefix has been validated.
    std::shared_ptr<std::uint8_t> frame_bytes_;
    std::size_t frame_bytes_read_{};
};

class IncrementalInlineBufferReader final {
public:
    IncrementalInlineBufferReader(MessageAllocatorLease allocator, WireMessageDecoder& decoder,
                                  DecodedFramePlan plan,
                                  std::unique_ptr<ReceivedInlineBuffers> buffers);
    [[nodiscard]] InlineBufferReadResult read_next(socket::Socket& socket);

private:
    MessageAllocatorLease allocator_;
    WireMessageDecoder& decoder_; // Borrowed from InboundMessageReceiver.
    DecodedFramePlan plan_;
    std::size_t inline_buffer_index_{};
    std::size_t inline_buffer_bytes_read_{};
    std::unique_ptr<ReceivedInlineBuffers> pending_inline_buffers_;
};

class IncrementalBufferReadersFactory final {
public:
    IncrementalBufferReadersFactory(MessageAllocatorLease allocator, WireMessageDecoder& decoder);
    // Allocation failures throw; returned readers are fully initialized.
    [[nodiscard]] std::unique_ptr<IncrementalFrameReader> create_frame_reader();
    [[nodiscard]] std::unique_ptr<IncrementalInlineBufferReader> create_inline_buffer_reader(DecodedFramePlan plan);

private:
    MessageAllocatorLease allocator_;
    WireMessageDecoder& decoder_; // Borrowed; outlives this per-message factory and its readers.
};

class IncrementalReceiver final : public IncrementalReceiverInterface {
public:
    IncrementalReceiver(MessageAllocatorLease allocator, WireMessageDecoder& decoder);
    [[nodiscard]] InboundReceiveResult receive_next(socket::Socket& socket) override;

private:
    enum class Stage { Frame, InlineBuffers };
    Stage stage_{Stage::Frame};
    IncrementalBufferReadersFactory reader_factory_;
    std::unique_ptr<IncrementalFrameReader> frame_reader_;
    std::unique_ptr<IncrementalInlineBufferReader> inline_buffer_reader_;
};
```

Each reader decodes once, after its input is complete. A `WouldBlock` leaves its progress and owned data in place;
decoder exceptions propagate to the EventLoop boundary:

```cpp
FrameReadResult IncrementalFrameReader::read_next(socket::Socket& socket) {
    const auto prefix_status = read_length_prefix(socket);
    if (prefix_status == PrefixReadStatus::WouldBlock) return {FrameReadStatus::WouldBlock, {}};
    if (prefix_status == PrefixReadStatus::PeerClosed) return {FrameReadStatus::PeerClosed, {}};
    if (frame_size_ == 0) {
        frame_size_ = parse_frame_length(length_prefix_);
        validate_frame_length(frame_size_); // Positive and at most the protocol limit.
        frame_bytes_ = allocate_frame_storage(frame_size_);
    }
    if (!read_frame_body_until_complete(socket)) return {FrameReadStatus::WouldBlock, {}};
    return {FrameReadStatus::Complete, decoder_.decode_frame(frame_bytes_, frame_size_)};
}

InlineBufferReadResult IncrementalInlineBufferReader::read_next(socket::Socket& socket) {
    if (!read_buffers_until_complete(socket)) return {IncrementalReadStatus::WouldBlock, {}};
    auto message = decoder_.make_message(std::move(plan_.frame), std::move(*pending_inline_buffers_));
    return {IncrementalReadStatus::Complete, std::move(message)};
}
```

`IncrementalReceiver` creates the frame reader before any message bytes are read. The frame reader accumulates the
4-byte prefix across `WouldBlock` results and validates that its decoded length is positive and within the protocol
limit (2 GiB). EOF before any prefix byte returns `PeerClosed`; EOF after a partial prefix throws `ProtocolError`.
After validation, the reader allocates exactly the frame size through the message allocator's `arrow::MemoryPool`
interface and reads the body, retaining both prefix and body progress across `WouldBlock`.

The frame reader's shared-pointer deleter retains the allocator as a `MessageBufferReleaser` and calls `Free` with the
original size and alignment. When the body is complete, `IncrementalFrameReader` calls
`WireMessageDecoder::decode_frame()`. The ownership-taking `DecodedFrame::decode()` overload verifies the FlatBuffer
and retains the storage without copying; the span overload remains available for callers that need copy semantics.
The reader returns the resulting `DecodedFramePlan` to `IncrementalReceiver`, which passes it to the inline-buffer
reader factory.

```cpp
std::unique_ptr<IncrementalFrameReader>
IncrementalBufferReadersFactory::create_frame_reader() {
    return std::make_unique<IncrementalFrameReader>(allocator_, decoder_);
}

std::shared_ptr<std::uint8_t>
IncrementalFrameReader::allocate_frame_storage(std::size_t size) const {
    constexpr auto alignment = alignof(std::max_align_t);
    auto* bytes = static_cast<std::uint8_t*>(allocator_.allocator->Allocate(
        static_cast<std::int64_t>(size), alignment));
    if (!bytes) throw std::bad_alloc();
    return std::shared_ptr<std::uint8_t>(
        bytes, FrameBufferDeleter{allocator_.allocator, static_cast<std::int64_t>(size), alignment});
}
```

The frame buffer and decoded frame share this ownership. A `WouldBlock` retains the allocation and read offset in the
frame reader. On a read, verification, or later message-construction failure, the last owner releases the allocation
exactly once. On success, the decoded frame keeps the frame bytes alive for as long as its FlatBuffer views are used.

`IncrementalReceiver` passes the decoded frame plan to
`IncrementalBufferReadersFactory::create_inline_buffer_reader()`. The factory allocates the planned Arrow buffers
through the message allocator and constructs the buffer reader with the decoder, frame, plan, and initialized
collection. The collection retains the allocator only when it has buffers and the allocator does not have global
lifetime:

```cpp
IncrementalReceiver::IncrementalReceiver(MessageAllocatorLease allocator, WireMessageDecoder& decoder)
    : reader_factory_(std::move(allocator), decoder) {}

std::unique_ptr<IncrementalInlineBufferReader>
IncrementalBufferReadersFactory::create_inline_buffer_reader(DecodedFramePlan plan) {
    std::shared_ptr<MessageBufferReleaser> allocator_lifetime;
    if (!plan.inline_buffers.sizes.empty() && !allocator_.allocator_has_global_lifetime) {
        allocator_lifetime = allocator_.allocator;
    }
    auto buffers =
        std::make_unique<ReceivedInlineBuffers>(std::move(allocator_lifetime));
    for (const auto size : plan.inline_buffers.sizes) {
        auto buffer = allocate_arrow_buffer(allocator_, size);
        if (!buffer) throw std::runtime_error(buffer.error().message());
        buffers->push_back(std::move(buffer.value()));
    }
    auto reader = std::make_unique<IncrementalInlineBufferReader>(
        allocator_, decoder_, std::move(plan), std::move(buffers));
    return reader;
}
```

`IncrementalReceiver::receive_next()` advances the message stages and keeps only orchestration state. The frame reader
retains frame bytes and progress across `WouldBlock`; once complete, it decodes and transfers the frame plan. The
inline-buffer reader retains that plan, allocations, and progress across `WouldBlock`, then decodes and returns the
typed message:

```cpp
InboundReceiveResult IncrementalReceiver::receive_next(socket::Socket& socket) {
    while (true) {
        if (stage_ == Stage::Frame) {
            if (!frame_reader_) frame_reader_ = reader_factory_.create_frame_reader();
            auto frame = frame_reader_->read_next(socket);
            if (frame.status == FrameReadStatus::WouldBlock) return would_block();
            if (frame.status == FrameReadStatus::PeerClosed) return peer_closed();
            frame_reader_.reset();
            inline_buffer_reader_ = reader_factory_.create_inline_buffer_reader(
                std::move(*frame.plan));
            stage_ = Stage::InlineBuffers;
        } else {
            auto result = inline_buffer_reader_->read_next(socket);
            if (result.status == IncrementalReadStatus::WouldBlock) return would_block();
            return message_ready(std::move(*result.message));
        }
    }
}
```

`IncrementalReceiver` creates the frame reader at message start and the inline-buffer reader from the completed frame
plan. Both readers are fully initialized by the factory and expose no `begin()` method. The frame reader returns
`WouldBlock` while retaining prefix or body progress, and returns `PeerClosed` only when EOF occurs before any prefix
byte. EOF mid-prefix, mid-frame, or before all planned inline buffers arrive throws `ProtocolError`.
`WireMessageDecoder::decode_frame()` validates the FlatBuffer structure, supported buffer transport, buffer count and
lengths, and total message size before the inline-buffer reader allocates. An empty plan makes the inline-buffer
reader's `read_next()` complete immediately with an `InboundMessage` after message construction.

The per-message `IncrementalBufferReadersFactory` holds the lease acquired by `IncrementalReceiverFactory` and a
borrowed decoder reference, then passes both to each newly created reader. The frame helper's custom deleter always
keeps one shared `MessageBufferReleaser`,
including when the allocator has global lifetime, because frame storage must be returned through `Free`. The
inline-buffer helper keeps the same shared releaser in `ReceivedInlineBuffers` only for a non-global allocator; its
owner member is declared before the buffer vector so buffers are destroyed first. The inline-buffer reader passes the
decoded frame and completed collection to `WireMessageDecoder::make_message()`. On completion, the typed inbound
message moves to `IncrementalReceiver`; on failure, helper-owned frame storage and partial inline buffers are
released by their owners.
`arrow::Buffer` remains internal and does not appear in public Context or Call interfaces; see the
[allocator-pool lifetime policy](allocator_pool_design.md#allocator-interfaces-and-buffer-release).

The frame reader reports `PeerClosed` only when EOF occurs before any prefix byte, and `IncrementalReceiver` forwards
that result. EOF mid-prefix, mid-frame, or before all planned inline buffers arrive throws `ProtocolError`. Socket
operations retry `EINTR` and throw `std::system_error` for `EAGAIN` or `EWOULDBLOCK`; the readers translate those
would-block errors to `WouldBlock` while retaining progress. Other I/O failures remain exceptions. The inline-buffer reader returns
`Complete` with an `InboundMessage` only after `make_message()` succeeds. The readers do not validate call ordering or
change call state.
`InboundMessageReceiver` performs no socket I/O; `WireMessageDecoder` performs no socket I/O; each reader coordinates
one socket-read phase with its corresponding decode phase.

## IncrementalReceiver message sequence

The [IncrementalReceiver message sequence](event_loop_incremental_receiver_sequence.mmd) shows the orchestration for
one message: creating each reader through the factory and calling it. Reader-internal socket, allocation, and decode
steps are shown in the separate detail sequences below.

![IncrementalReceiver reads one message](event_loop_incremental_receiver_sequence.svg)

### IncrementalFrameReader sequence

The [frame-reader sequence](event_loop_incremental_frame_reader_sequence.mmd) shows prefix and body progress,
allocation after prefix validation, frame decoding, and the reader's `WouldBlock` and EOF outcomes.

![IncrementalFrameReader reads and decodes one frame](event_loop_incremental_frame_reader_sequence.svg)

### IncrementalInlineBufferReader sequence

The [inline-buffer-reader sequence](event_loop_incremental_inline_buffer_reader_sequence.mmd) shows vectorized reads
over the remaining buffer spans, progress updates after partial reads, and typed message construction.

![IncrementalInlineBufferReader reads buffers and constructs a message](event_loop_incremental_inline_buffer_reader_sequence.svg)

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
