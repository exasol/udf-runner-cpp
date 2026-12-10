# IncrementalReceiver Design

## Context and goals

### Per-message decode boundary
`IncrementalReceiver` orchestrates frame reading and then inline-buffer reading for one inbound
message; `InboundMessageReceiver` owns reader lifetime, and EventLoop owns the socket and converts
propagated exceptions to `ErrorInfo` .

### Allocator boundary
The [MessageAllocatorLease class contract](#class-messageallocatorlease) defines the per-message
allocator lifetime; Arrow buffer ownership stays inside the bridge and outside public Context or
Call interfaces.

## Constraints and strategy

### Protocol framing
The [low-level protocol](../../protocol/low_level/protocol.md) and
[data-stream rules](../../protocol/low_level/data_stream.md) define frame length, size limits, and
inline-buffer order; the frame reader validates the length before allocating or decoding.

### WouldBlock progress
Socket `EAGAIN` and `EWOULDBLOCK` become `WouldBlock` while the active reader retains progress;
malformed input throws `ProtocolError` , and other socket failures propagate as `std::system_error`
.

## Structure

### Reader components
Each message uses a factory, frame reader, inline-buffer reader, and decoder; the factory and
readers retain the message allocator lease, while the decoder has no socket state.

| Component | Responsibility | Owns |
| --- | --- | --- |
| [`IncrementalReceiver`](#class-incrementalreceiver) | Orchestrates frame and inline-buffer stages for one message | Stage, factory, and active reader |
| [`IncrementalBufferReadersFactory`](#class-incrementalbufferreadersfactory) | Creates initialized frame and inline-buffer readers | Allocator lease and borrowed decoder reference |
| [`IncrementalFrameReader`](#class-incrementalframereader) | Reads and validates the prefix and frame body, then decodes a plan | Allocator lease, decoder reference, progress, and frame storage |
| [`IncrementalInlineBufferReader`](#class-incrementalinlinebufferreader) | Reads planned buffers and constructs the typed message | Allocator lease, decoder reference, plan, partial buffers, and progress |
| [`WireMessageDecoder`](#class-wiremessagedecoder) | Verifies frame metadata, plans buffers, and creates typed messages | No socket state |

### Reader ownership structure
The receiver creates each stage reader through its factory, and both readers use the decoder and
message allocator lease while reading EventLoop's borrowed socket.

![IncrementalReceiver ownership structure](diagrams/incremental_receiver_structure.svg)

[Mermaid source](diagrams/incremental_receiver_structure.mmd)

### Class: IncrementalReceiver

#### Context and goals

##### Stage orchestration
`IncrementalReceiver` creates the frame reader at message start, transfers its decoded plan to the
inline-buffer reader, and returns a typed message only after both phases complete.

#### Constraints and strategy

##### Reader initialization
The factory fully initializes each reader at creation, so neither stage has a separate `begin()`
operation.

#### Structure

##### Active stages
The receiver owns one factory and the active frame or inline-buffer reader, and its stage state
records which reader supplies the next result.

```mermaid
classDiagram
    class IncrementalReceiver
    class IncrementalBufferReadersFactory
    class IncrementalFrameReader
    class IncrementalInlineBufferReader
    IncrementalReceiver *-- IncrementalBufferReadersFactory
    IncrementalReceiver o-- IncrementalFrameReader
    IncrementalReceiver o-- IncrementalInlineBufferReader
```

#### Interfaces

##### Receiver interface
`receive_next()` returns an inbound result and uses the EventLoop socket by reference;
[InboundMessageReceiver](event_loop_read_path_design.md#class-inboundmessagereceiver) owns this
interface boundary.

```cpp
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

#### Behavior

##### Frame-to-buffer transition
A complete frame releases the frame reader, moves its plan into a newly created inline-buffer
reader, and advances the receiver to the inline-buffer stage; a would-block result leaves the active
reader and stage unchanged.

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

##### Message stage sequence
The sequence shows frame-reader creation and completion followed by inline-buffer reader creation
and typed message completion.

![IncrementalReceiver reads one message](diagrams/event_loop_incremental_receiver_sequence.svg)

[Mermaid source](diagrams/event_loop_incremental_receiver_sequence.mmd)

#### Cross-cutting concepts and decisions

##### Reader handoff
A decoded frame plan moves once from the frame reader to the inline-buffer reader, and the final
`InboundMessage` moves once to `InboundMessageReceiver` .

#### Quality and risks

##### Empty inline-buffer plan
An empty plan makes the inline-buffer reader complete immediately after constructing the typed
message.

### Class: IncrementalBufferReadersFactory

#### Context and goals

##### Reader construction
The factory creates one frame reader at message start and creates an inline-buffer reader only after
frame decoding supplies its buffer plan.

#### Constraints and strategy

##### Borrowed decoder lifetime
The factory borrows `WireMessageDecoder` from `InboundMessageReceiver` , which outlives the
per-message factory and every reader it creates.

#### Structure

##### Lease and decoder references
The factory stores the allocator lease and borrowed decoder reference and passes both to each
initialized stage reader.

```mermaid
classDiagram
    class IncrementalBufferReadersFactory
    class MessageAllocatorLease
    class WireMessageDecoder
    class IncrementalFrameReader
    class IncrementalInlineBufferReader
    IncrementalBufferReadersFactory *-- MessageAllocatorLease
    IncrementalBufferReadersFactory ..> WireMessageDecoder : borrowed
    IncrementalBufferReadersFactory ..> IncrementalFrameReader : creates
    IncrementalBufferReadersFactory ..> IncrementalInlineBufferReader : creates
```

#### Interfaces

##### Reader factory contract
Allocation failures propagate, and each returned reader is ready to read without a later
initialization call.

```cpp
class IncrementalBufferReadersFactory final {
public:
    IncrementalBufferReadersFactory(MessageAllocatorLease allocator, WireMessageDecoder& decoder);
    [[nodiscard]] std::unique_ptr<IncrementalFrameReader> create_frame_reader();
    [[nodiscard]] std::unique_ptr<IncrementalInlineBufferReader>
    create_inline_buffer_reader(DecodedFramePlan plan);

private:
    MessageAllocatorLease allocator_;
    WireMessageDecoder& decoder_;
};
```

#### Behavior

##### Allocate planned Arrow buffers
The factory allocates buffers in wire order through the message allocator and creates the inline
reader with the initialized collection, decoded frame plan, and borrowed decoder.

##### Factory creation sketch
The factory retains allocator lifetime only for nonempty inline-buffer collections whose allocator
does not have global lifetime.

```cpp
std::unique_ptr<IncrementalInlineBufferReader>
IncrementalBufferReadersFactory::create_inline_buffer_reader(DecodedFramePlan plan) {
    std::shared_ptr<MessageBufferReleaser> allocator_lifetime;
    if (!plan.inline_buffers.sizes.empty() && !allocator_.allocator_has_global_lifetime) {
        allocator_lifetime = allocator_.allocator;
    }
    auto buffers = std::make_unique<ReceivedInlineBuffers>(std::move(allocator_lifetime));
    for (const auto size : plan.inline_buffers.sizes) {
        auto buffer = allocate_arrow_buffer(allocator_, size);
        if (!buffer) throw std::runtime_error(buffer.error().message());
        buffers->push_back(std::move(buffer.value()));
    }
    return std::make_unique<IncrementalInlineBufferReader>(
        allocator_, decoder_, std::move(plan), std::move(buffers));
}
```

#### Cross-cutting concepts and decisions

##### One allocator lease per message
Both stage readers receive the lease defined by
[MessageAllocatorLease](#class-messageallocatorlease) , so all storage for one message follows its
allocator lifetime policy.

#### Quality and risks

##### Allocation failure
Allocation failures propagate to EventLoop, and already-created owners release their storage as the
factory unwinds.

### Class: IncrementalFrameReader

#### Context and goals

##### Prefix and frame body
The frame reader accumulates the four-byte length prefix and frame body, then passes completed frame
storage to `WireMessageDecoder` for validation and plan creation.

#### Constraints and strategy

##### Frame length validation
The decoded length must be positive and no greater than the protocol limit of 2 GiB before frame
storage is allocated.

#### Structure

##### Progress and frame storage
The reader owns prefix and body offsets, the allocator lease, a borrowed decoder reference, and
allocator-backed frame storage until the plan takes shared ownership.

```mermaid
classDiagram
    class IncrementalFrameReader
    class MessageAllocatorLease
    class WireMessageDecoder
    class DecodedFramePlan
    IncrementalFrameReader *-- MessageAllocatorLease
    IncrementalFrameReader ..> WireMessageDecoder : borrowed
    IncrementalFrameReader ..> DecodedFramePlan : returns
```

#### Interfaces

##### Frame read result
A complete read returns a `DecodedFramePlan` , `WouldBlock` retains progress, and `PeerClosed` is
reserved for EOF before any prefix byte.

```cpp
enum class FrameReadStatus { Complete, WouldBlock, PeerClosed };
struct FrameReadResult {
    FrameReadStatus status;
    std::optional<DecodedFramePlan> plan; // Set only for Complete.
};

class IncrementalFrameReader final {
public:
    IncrementalFrameReader(MessageAllocatorLease allocator, WireMessageDecoder& decoder);
    [[nodiscard]] FrameReadResult read_next(socket::Socket& socket);
};
```

#### Behavior

##### Decode after the complete body
The frame reader validates the prefix, allocates exactly the validated frame size, retains the body
offset across would-block, and invokes `decode_frame()` once the complete body arrives.

##### Frame read sketch
EOF before any prefix byte returns `PeerClosed` ; EOF after a partial prefix or during the body
throws `ProtocolError` .

```cpp
FrameReadResult IncrementalFrameReader::read_next(socket::Socket& socket) {
    const auto prefix_status = read_length_prefix(socket);
    if (prefix_status == PrefixReadStatus::WouldBlock) return {FrameReadStatus::WouldBlock, {}};
    if (prefix_status == PrefixReadStatus::PeerClosed) return {FrameReadStatus::PeerClosed, {}};
    if (frame_size_ == 0) {
        frame_size_ = parse_frame_length(length_prefix_);
        validate_frame_length(frame_size_);
        frame_bytes_ = allocate_frame_storage(frame_size_);
    }
    if (!read_frame_body_until_complete(socket)) return {FrameReadStatus::WouldBlock, {}};
    return {FrameReadStatus::Complete, decoder_.decode_frame(frame_bytes_, frame_size_)};
}
```

##### Frame-reader sequence
The sequence shows length-prefix progress, allocation after validation, body reads, frame decoding,
and the would-block and EOF outcomes.

![IncrementalFrameReader reads and decodes one frame](diagrams/event_loop_incremental_frame_reader_sequence.svg)

[Mermaid source](diagrams/event_loop_incremental_frame_reader_sequence.mmd)

#### Cross-cutting concepts and decisions

##### Frame allocation release
The shared-pointer deleter retains `MessageBufferReleaser` and calls `Free` with the original size
and alignment; when decoding succeeds, the decoded frame shares that ownership without copying.

##### Allocator-backed allocation sketch
The frame reader allocates the validated frame size with maximum alignment and attaches the original
size, alignment, and releaser to the shared pointer.

```cpp
std::shared_ptr<std::uint8_t>
IncrementalFrameReader::allocate_frame_storage(std::size_t size) const {
    constexpr auto alignment = alignof(std::max_align_t);
    auto* bytes = static_cast<std::uint8_t*>(allocator_.allocator->Allocate(
        static_cast<std::int64_t>(size), alignment));
    if (!bytes) throw std::bad_alloc();
    return std::shared_ptr<std::uint8_t>(
        bytes, FrameBufferDeleter{allocator_.allocator,
                                  static_cast<std::int64_t>(size), alignment});
}
```

#### Quality and risks

##### Partial frame cleanup
On read or verification failure, the last owner releases the allocation once; a would-block result
retains the same allocation and read offset.

### Class: IncrementalInlineBufferReader

#### Context and goals

##### Planned buffer assembly
The inline-buffer reader fills the planned Arrow buffers in wire order and constructs the typed
inbound message after all planned bytes arrive.

#### Constraints and strategy

##### Inline-buffer completion
EOF before all planned inline buffers arrive throws `ProtocolError` , and socket backpressure
retains both the plan and partial buffer progress.

#### Structure

##### Plan and partial buffer ownership
The reader owns its allocator lease, decoder reference, decoded frame plan, current buffer index and
offset, and pending buffer collection.

```mermaid
classDiagram
    class IncrementalInlineBufferReader
    class MessageAllocatorLease
    class DecodedFramePlan
    class ReceivedInlineBuffers
    class WireMessageDecoder
    IncrementalInlineBufferReader *-- MessageAllocatorLease
    IncrementalInlineBufferReader *-- DecodedFramePlan
    IncrementalInlineBufferReader *-- ReceivedInlineBuffers
    IncrementalInlineBufferReader ..> WireMessageDecoder : borrowed
```

#### Interfaces

##### Inline-buffer read result
The reader returns `WouldBlock` while any planned bytes remain and returns a typed message only
after message construction succeeds.

```cpp
enum class IncrementalReadStatus { Complete, WouldBlock };
struct InlineBufferReadResult {
    IncrementalReadStatus status;
    std::optional<InboundMessage> message; // Set only for Complete.
};

class IncrementalInlineBufferReader final {
public:
    IncrementalInlineBufferReader(MessageAllocatorLease allocator, WireMessageDecoder& decoder,
                                 DecodedFramePlan plan,
                                 std::unique_ptr<ReceivedInlineBuffers> buffers);
    [[nodiscard]] InlineBufferReadResult read_next(socket::Socket& socket);
};
```

#### Behavior

##### Construct after vectorized reads
The reader fills remaining buffer spans, updates the current buffer index and byte offset after
partial reads, and calls `make_message()` after all spans are complete.

##### Inline-buffer read sketch
The reader moves the verified frame and completed buffer collection to the decoder once and returns
the resulting message.

```cpp
InlineBufferReadResult IncrementalInlineBufferReader::read_next(socket::Socket& socket) {
    if (!read_buffers_until_complete(socket)) return {IncrementalReadStatus::WouldBlock, {}};
    auto message = decoder_.make_message(std::move(plan_.frame), std::move(*pending_inline_buffers_));
    return {IncrementalReadStatus::Complete, std::move(message)};
}
```

##### Inline-buffer reader sequence
The sequence shows vectorized reads over remaining spans, offset updates, and typed message
construction.

![IncrementalInlineBufferReader reads buffers and constructs a message](diagrams/event_loop_incremental_inline_buffer_reader_sequence.svg)

[Mermaid source](diagrams/event_loop_incremental_inline_buffer_reader_sequence.mmd)

#### Cross-cutting concepts and decisions

##### Message buffer release ownership
The [ReceivedInlineBuffers contract](#class-receivedinlinebuffers) defines allocator retention and
member destruction order for partial buffers.

#### Quality and risks

##### Incomplete buffer cleanup
On failure, the reader and its collection release partial Arrow buffers through their retained
owners.

### Class: WireMessageDecoder

#### Context and goals

##### Decode boundary
`WireMessageDecoder` verifies frame structure and metadata, derives inline-buffer sizes, and
constructs typed inbound messages without performing socket I/O.

#### Constraints and strategy

##### Metadata verification
The decoder validates supported buffer transport, buffer count and lengths, and total message size
before the factory allocates planned buffers.

#### Structure

##### Stateless decoder
The decoder owns no socket or message progress state and is borrowed by the per-message readers.

```mermaid
classDiagram
    class WireMessageDecoder
    class DecodedFramePlan
    class InboundMessage
    WireMessageDecoder ..> DecodedFramePlan : creates
    WireMessageDecoder ..> InboundMessage : creates
```

#### Interfaces

##### Decoder operations
The decoder separates frame verification and buffer planning from final typed message construction.

```cpp
class WireMessageDecoder final {
public:
    [[nodiscard]] DecodedFramePlan decode_frame(
        std::shared_ptr<const std::uint8_t> bytes, std::size_t size) const;
    [[nodiscard]] InboundMessage make_message(
        std::shared_ptr<const protocol::DecodedFrame> frame,
        ReceivedInlineBuffers buffers) const;
};
```

#### Behavior

##### Frame plan construction
`decode_frame()` verifies the FlatBuffer, retains allocator-backed bytes without copying, and
returns the verified frame with wire-order inline-buffer sizes.

##### Typed message construction
`make_message()` combines the verified frame and completed buffers into one typed `InboundMessage` ;
protocol failures propagate as `ProtocolError` .

#### Cross-cutting concepts and decisions

##### Frame storage ownership
The [DecodedFrame ownership contract](#class-decodedframe) keeps the shared frame storage alive for
every FlatBuffer view.

#### Quality and risks

##### Decode failure propagation
Verification and typed-message construction failures propagate to the EventLoop inbound dispatch
boundary.

### Class: ReceivedInlineBuffers

#### Context and goals

##### Buffer collection
`ReceivedInlineBuffers` owns the received Arrow buffers in wire order and keeps their allocator
alive when allocator lifetime is not global.

#### Constraints and strategy

##### Destruction order
The allocator owner is declared before the buffer vector so the buffers are destroyed before their
allocator lifetime owner.

#### Structure

##### Buffer and allocator members
The collection owns one optional releaser and a vector of unique buffer owners.

```mermaid
classDiagram
    class ReceivedInlineBuffers
    class MessageBufferReleaser
    class ArrowBuffer
    ReceivedInlineBuffers o-- MessageBufferReleaser : optional lifetime
    ReceivedInlineBuffers *-- ArrowBuffer : ordered buffers
```

#### Interfaces

##### Buffer collection contract
The collection is move-only, exposes indexed read access, and accepts owned Arrow buffers.

```cpp
class MessageBufferReleaser;
namespace arrow { class Buffer; }

class ReceivedInlineBuffers final {
public:
    explicit ReceivedInlineBuffers(std::shared_ptr<MessageBufferReleaser> allocator_lifetime = {});
    ~ReceivedInlineBuffers();
    ReceivedInlineBuffers(const ReceivedInlineBuffers&) = delete;
    ReceivedInlineBuffers& operator=(const ReceivedInlineBuffers&) = delete;
    ReceivedInlineBuffers(ReceivedInlineBuffers&&) noexcept;
    ReceivedInlineBuffers& operator=(ReceivedInlineBuffers&&) noexcept;
    void push_back(std::unique_ptr<arrow::Buffer>&& buffer);
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] const arrow::Buffer& operator[](std::size_t index) const;

private:
    std::shared_ptr<MessageBufferReleaser> allocator_lifetime_;
    std::vector<std::unique_ptr<arrow::Buffer>> buffers_;
};
```

#### Behavior

##### Buffer insertion order
`push_back()` appends each owned buffer in the order specified by the verified frame plan.

#### Cross-cutting concepts and decisions

##### Arrow type boundary
The collection keeps `arrow::Buffer` internal to the Arrow bridge and does not expose Arrow C++
types through the core API.

#### Quality and risks

##### Allocator lifetime
A non-global allocator remains alive until the last buffer using it has been destroyed.

### Class: InlineBufferPlan

#### Context and goals

##### Wire-order buffer sizes
`InlineBufferPlan` stores the inline-buffer sizes derived from verified frame metadata in wire
order.

#### Constraints and strategy

##### Verified metadata source
The decoder creates the plan only after frame metadata has been verified.

#### Structure

##### Size collection
The plan owns a vector of byte sizes and has no allocator or socket state.

```mermaid
classDiagram
    class InlineBufferPlan
    InlineBufferPlan o-- size_t
```

#### Interfaces

##### Inline buffer plan declaration
The plan contains one ordered size entry for each inline buffer.

```cpp
struct InlineBufferPlan {
    std::vector<std::size_t> sizes;
};
```

#### Behavior

##### Reader allocation input
The factory allocates one Arrow buffer for each size in the recorded order.

#### Cross-cutting concepts and decisions

##### Frame plan composition
`DecodedFramePlan` combines this plan with the verified frame consumed by the inline-buffer reader.

#### Quality and risks

##### Size validation
The decoder validates buffer count and lengths before producing this plan.

### Class: DecodedFramePlan

#### Context and goals

##### Verified frame handoff
`DecodedFramePlan` transfers the verified frame and its inline-buffer plan from the frame reader to
the inline-buffer reader.

#### Constraints and strategy

##### Single ownership transfer
The plan moves between readers and is not copied during the stage transition.

#### Structure

##### Frame and plan members
The value owns a shared decoded frame and an ordered `InlineBufferPlan` .

```mermaid
classDiagram
    class DecodedFramePlan
    class DecodedFrame
    class InlineBufferPlan
    DecodedFramePlan o-- DecodedFrame
    DecodedFramePlan *-- InlineBufferPlan
```

#### Interfaces

##### Decoded frame plan declaration
The declaration couples the shared verified frame with its planned inline buffers.

```cpp
struct DecodedFramePlan {
    std::shared_ptr<const protocol::DecodedFrame> frame;
    InlineBufferPlan inline_buffers;
};
```

#### Behavior

##### Stage transition
The frame reader returns the plan, and `IncrementalReceiver` moves it into the factory-created
inline-buffer reader.

#### Cross-cutting concepts and decisions

##### Verified metadata
Every planned buffer size comes from metadata validated by `WireMessageDecoder::decode_frame()` .

#### Quality and risks

##### Frame lifetime
The inline-buffer reader retains the plan until construction, and
[DecodedFrame](#class-decodedframe) owns the backing bytes referenced by its views.

### Class: MessageAllocatorLease

#### Context and goals

##### Per-message allocator identity
`MessageAllocatorLease` carries the allocator and its global-lifetime policy for one message's frame
and inline buffers.

#### Constraints and strategy

##### Allocator source
`InboundMessageReceiver` acquires the allocator from the Context-owned pool when it creates a
per-message reader.

#### Structure

##### Lease members
The lease stores a shared allocator owner and the global-lifetime flag.

```mermaid
classDiagram
    class MessageAllocatorLease
    class Allocator
    MessageAllocatorLease o-- Allocator
```

#### Interfaces

##### Lease declaration
The lease keeps the allocator and the pool's lifetime policy together.

```cpp
class Allocator;

struct MessageAllocatorLease {
    std::shared_ptr<Allocator> allocator;
    bool allocator_has_global_lifetime;
};
```

#### Behavior

##### Lease propagation
The factory passes the same lease to both readers it creates for a message.

#### Cross-cutting concepts and decisions

##### Buffer owner policy
Frame storage always retains a releaser; inline-buffer collections retain it only when the allocator
is not global.

#### Quality and risks

##### Pool lifetime
The Context keeps the allocator pool alive until EventLoop execution has ended.

### Class: DecodedFrame

#### Context and goals

##### Verified frame view
`protocol::DecodedFrame` exposes the verified FlatBuffer frame while retaining the backing bytes for
all views.

#### Constraints and strategy

##### Ownership-taking decode
The byte-owner overload accepts verified allocator-backed storage without copying; the span overload
remains available to callers that need copy semantics.

#### Structure

##### Backing storage
The decoded frame owns a shared byte pointer and its size, and its constructor is private to the
verified decode operations.

```mermaid
classDiagram
    class DecodedFrame
    class FrameBytes
    DecodedFrame *-- FrameBytes
```

#### Interfaces

##### Decoded frame API
The API provides an ownership-taking overload, a copying span overload, and access to the verified
frame view.

```cpp
namespace protocol {
class DecodedFrame {
public:
    [[nodiscard]] static std::shared_ptr<const DecodedFrame> decode(
        std::shared_ptr<const std::uint8_t> bytes, std::size_t size);
    [[nodiscard]] static std::shared_ptr<const DecodedFrame> decode(
        std::span<const std::uint8_t> bytes);
    [[nodiscard]] const Frame& frame() const;
private:
    DecodedFrame(std::shared_ptr<const std::uint8_t> bytes, std::size_t size);
    std::shared_ptr<const std::uint8_t> bytes_;
    std::size_t size_;
};
} // namespace protocol
```

#### Behavior

##### Frame access
`frame()` returns a view into the retained byte storage after verification.

#### Cross-cutting concepts and decisions

##### Shared frame lifetime
`DecodedFramePlan` and the final typed message share the decoded frame so FlatBuffer-backed views
remain valid.

#### Quality and risks

##### Verification failure
Invalid frame bytes fail during decode before a `DecodedFrame` is returned.

### Class: FrameBufferDeleter

#### Context and goals

##### Allocator-backed frame release
`FrameBufferDeleter` returns one allocated frame buffer through the allocator's `Free` operation.

#### Constraints and strategy

##### Original allocation metadata
The deleter retains the releaser, original size, and alignment needed to free the exact allocation.

#### Structure

##### Deleter state
The custom deleter travels with shared frame storage and retains one releaser even when its
allocator has global lifetime.

```mermaid
classDiagram
    class FrameBufferDeleter
    class MessageBufferReleaser
    FrameBufferDeleter o-- MessageBufferReleaser
```

#### Interfaces

##### Deleter declaration
The shared-pointer deleter calls `Free` with its recorded allocation metadata.

```cpp
struct FrameBufferDeleter {
    std::shared_ptr<MessageBufferReleaser> releaser;
    std::int64_t size;
    std::int64_t alignment;
    void operator()(std::uint8_t* bytes) const;
};
```

#### Behavior

##### Release operation
When the last shared frame owner is destroyed, the deleter calls
`releaser->Free(bytes, size, alignment)` .

#### Cross-cutting concepts and decisions

##### Frame ownership transfer
The decoded frame shares allocator-backed storage without copying it, so the releaser remains alive
for every FlatBuffer view.

#### Quality and risks

##### Exactly-once release
Shared ownership ensures the original allocation is returned once after the last frame view is
destroyed.

## Interfaces

### Message data and ownership types
The [InlineBufferPlan](#class-inlinebufferplan) , [DecodedFramePlan](#class-decodedframeplan) ,
[MessageAllocatorLease](#class-messageallocatorlease) ,
[FrameBufferDeleter](#class-framebufferdeleter) , and [DecodedFrame](#class-decodedframe)
subsections own their data declarations and lifetime contracts.

### Reader interface authority
The [reader factory](#class-incrementalbufferreadersfactory) ,
[frame reader](#class-incrementalframereader) ,
[inline-buffer reader](#class-incrementalinlinebufferreader) , and
[decoder](#class-wiremessagedecoder) subsections own their respective contracts;
`InboundMessageReceiver` owns the outer lifecycle in the
[read path design](event_loop_read_path_design.md#class-inboundmessagereceiver) .

## Behavior

### Incremental receive sequence
The [message stage sequence](#message-stage-sequence) ,
[frame-reader sequence](#frame-reader-sequence) , and
[inline-buffer reader sequence](#inline-buffer-reader-sequence) define progress and handoff for one
message.

## Cross-cutting concepts and decisions

### Allocator lease policy
The [MessageAllocatorLease](#class-messageallocatorlease) ,
[FrameBufferDeleter](#class-framebufferdeleter) , and
[ReceivedInlineBuffers](#class-receivedinlinebuffers) subsections own allocator retention rules for
message storage.

## Quality and risks

### Socket and reader errors
`EINTR` is retried by socket operations, would-block errors preserve progress, EOF at a message
boundary is reported as `PeerClosed` , and EOF mid-prefix, frame, or inline buffers throws
`ProtocolError` .
