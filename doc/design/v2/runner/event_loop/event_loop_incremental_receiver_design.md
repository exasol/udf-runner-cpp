# IncrementalReceiver Design

## Context and goals

### Purpose and scope
This document specifies how `IncrementalReceiver` reads and decodes one inbound message. It owns message-stage
orchestration and delegates frame and inline-buffer progress to factory-created readers. `InboundMessageReceiver`
owns the per-message lifecycle; EventLoop owns the socket and converts exceptions to `ErrorInfo` at the inbound
dispatch boundary. See the [read path design](event_loop_read_path_design.md#inboundmessagereceiver) for dispatch, reader lifecycle, and
inbound call handling. The [allocator-pool design](../allocator_pool_design.md#allocator-interfaces-and-buffer-release)
defines allocator and buffer-release contracts.

The low-level protocol and [data-stream rules](../../protocol/low_level/data_stream.md) remain authoritative for framing,
size limits, and wire behavior. Reader failures propagate as exceptions: malformed input throws `ProtocolError`, and
socket failures use `std::system_error`. Socket `EAGAIN` and `EWOULDBLOCK` are translated by the active reader to a
`WouldBlock` result while preserving read progress.


## Constraints and strategy

### Governing constraints
Frame size limits, framing, and inline-buffer order follow the low-level protocol. Readers preserve partial progress
across `WouldBlock` and propagate protocol and socket failures to EventLoop.

## Structure

### Reader components

| Component | Responsibility | Owns |
| --- | --- | --- |
| `IncrementalReceiver` | Orchestrates frame reading, then inline-buffer reading, for one message | Stage, helper factory, and active reader |
| `IncrementalBufferReadersFactory` | Creates a frame reader at message start and an inline-buffer reader after frame decoding | Message allocator lease and borrowed decoder reference |
| `IncrementalFrameReader` | Reads and validates the length prefix, reads the frame body, then decodes it into a plan | Allocator lease, decoder reference, prefix and frame progress, and allocator-backed frame storage |
| `IncrementalInlineBufferReader` | Reads the planned inline buffers and constructs the typed inbound message | Allocator lease, decoder reference, decoded frame plan, partial buffers, and buffer-read progress |
| `WireMessageDecoder` | Verifies frame metadata, plans inline buffers, and constructs typed inbound messages | No socket state |

### Reader ownership structure
The receiver creates frame and inline-buffer readers through its factory. Both readers use the decoder and message
allocator lease while reading from EventLoop’s socket.

![IncrementalReceiver ownership structure](diagrams/incremental_receiver_structure.svg)

[Mermaid source](diagrams/incremental_receiver_structure.mmd)

## Interfaces

### Reader interfaces and orchestration

The helper factory receives the lease and a borrowed decoder reference. It fully initializes each reader at creation,
so neither reader needs a `begin()` method. The frame reader is created when a message starts. Once it returns a
`DecodedFramePlan`, the factory allocates the planned Arrow buffers and creates the inline-buffer reader.
`InboundReceiveResult` and `IncrementalReceiverInterface` define the handoff contract with `InboundMessageReceiver`;
their declarations are shown in the [read path design](event_loop_read_path_design.md#inboundmessagereceiver).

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
[allocator-pool lifetime policy](../allocator_pool_design.md#allocator-interfaces-and-buffer-release).

The frame reader reports `PeerClosed` only when EOF occurs before any prefix byte, and `IncrementalReceiver` forwards
that result. EOF mid-prefix, mid-frame, or before all planned inline buffers arrive throws `ProtocolError`. Socket
operations retry `EINTR` and throw `std::system_error` for `EAGAIN` or `EWOULDBLOCK`; the readers translate those
would-block errors to `WouldBlock` while retaining progress. Other I/O failures remain exceptions. The inline-buffer reader returns
`Complete` with an `InboundMessage` only after `make_message()` succeeds. The readers do not validate call ordering or
change call state.
`InboundMessageReceiver` performs no socket I/O; `WireMessageDecoder` performs no socket I/O; each reader coordinates
one socket-read phase with its corresponding decode phase.

## Behavior

### IncrementalReceiver message sequence

The [IncrementalReceiver message sequence](diagrams/event_loop_incremental_receiver_sequence.mmd) shows the orchestration for
one message: creating each reader through the factory and calling it. Reader-internal socket, allocation, and decode
steps are shown in the separate detail sequences below.

![IncrementalReceiver reads one message](diagrams/event_loop_incremental_receiver_sequence.svg)

#### IncrementalFrameReader sequence

The [frame-reader sequence](diagrams/event_loop_incremental_frame_reader_sequence.mmd) shows prefix and body progress,
allocation after prefix validation, frame decoding, and the reader's `WouldBlock` and EOF outcomes.

![IncrementalFrameReader reads and decodes one frame](diagrams/event_loop_incremental_frame_reader_sequence.svg)

#### IncrementalInlineBufferReader sequence

The [inline-buffer-reader sequence](diagrams/event_loop_incremental_inline_buffer_reader_sequence.mmd) shows vectorized reads
over the remaining buffer spans, progress updates after partial reads, and typed message construction.

![IncrementalInlineBufferReader reads buffers and constructs a message](diagrams/event_loop_incremental_inline_buffer_reader_sequence.svg)

## Cross-cutting concepts and decisions

### Message data and ownership

`DecodedFramePlan` couples the verified frame with the inline-buffer sizes derived from its metadata. Each message uses
one allocator lease. The frame allocation always retains a releaser so it can be returned through `Free`; received
Arrow buffers retain the allocator only when it does not have global lifetime. `ReceivedInlineBuffers` declares the
allocator owner before its buffer collection so buffers are destroyed first.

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

```

`DecodedFrame::decode(bytes, size)` takes ownership of verified allocator-backed frame storage without copying. The
span overload remains available for callers that need copy semantics. The frame deleter records the original size and
alignment and calls the retained releaser's `Free` method.

## Quality and risks

### Reader failure handling
Malformed frames and invalid metadata propagate as `ProtocolError`; socket failures propagate as `std::system_error`.
EventLoop converts either failure at the inbound dispatch boundary, and destroying the active reader releases partial
message storage.
