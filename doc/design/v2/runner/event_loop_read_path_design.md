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

### `InboundMessageReceiver`

`InboundMessageReceiver` owns frame reception, `WireMessageDecoder`, and the active `IncrementalReceiver`. The socket
remains owned by `EventLoop` and is passed by reference. `receive_next()` returns at most one wire-decoded message,
or reports that the socket would block, has closed, or failed:

```cpp
struct InlineBufferPlan {
    std::vector<std::size_t> sizes; // In wire order; derived from verified frame metadata.
};

struct DecodedFramePlan {
    std::shared_ptr<const protocol::DecodedFrame> frame;
    InlineBufferPlan inline_buffers;
};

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
    std::vector<std::unique_ptr<arrow::Buffer>> buffers_; // Wire order; allocated from one message allocator.
};

struct InboundReceiveResult {
    enum class Status { MessageReady, WouldBlock, PeerClosed, Failed };
    Status status;
    std::optional<InboundMessage> message; // Set only for MessageReady.
    std::optional<ErrorInfo> error;        // Set only for Failed.
};

struct FrameDecodeResult {
    std::optional<DecodedFramePlan> plan; // Empty if verification or metadata validation failed.
    std::optional<ErrorInfo> error;
};

struct MessageDecodeResult {
    std::optional<InboundMessage> message; // Empty if message construction failed.
    std::optional<ErrorInfo> error;
};

class WireMessageDecoder final {
public:
    [[nodiscard]] FrameDecodeResult decode_frame(std::span<const std::uint8_t> bytes) const;
    [[nodiscard]] MessageDecodeResult make_message(
        std::shared_ptr<const protocol::DecodedFrame> frame, ReceivedInlineBuffers buffers) const;
};

struct InlineBufferReceiveResult {
    enum class Status { Complete, WouldBlock, Failed };
    Status status;
    std::unique_ptr<ReceivedInlineBuffers> completed_buffers; // Set only for Complete.
    std::optional<ErrorInfo> error; // Set only for Failed.

    ~InlineBufferReceiveResult() = default;
    InlineBufferReceiveResult(InlineBufferReceiveResult&&) = default;
};

class IncrementalReceiverInterface {
public:
    virtual ~IncrementalReceiverInterface() = default;
    [[nodiscard]] virtual InlineBufferReceiveResult receive_next(socket::Socket& socket) = 0;
};

class InboundMessageReceiver final {
public:
    using IncrementalReceiverFactory =
        std::function<std::unique_ptr<IncrementalReceiverInterface>(AllocatorPool&, InlineBufferPlan)>;

    InboundMessageReceiver(AllocatorPool& allocator_pool, IncrementalReceiverFactory receiver_factory);

    InboundMessageReceiver(const InboundMessageReceiver&) = delete;
    InboundMessageReceiver& operator=(const InboundMessageReceiver&) = delete;
    InboundMessageReceiver(InboundMessageReceiver&&) = delete;
    InboundMessageReceiver& operator=(InboundMessageReceiver&&) = delete;

    [[nodiscard]] InboundReceiveResult receive_next(socket::Socket& socket);

private:
    [[nodiscard]] std::optional<InboundReceiveResult> receive_frame(socket::Socket& socket);
    [[nodiscard]] InboundReceiveResult receive_pending_message(socket::Socket& socket);

    AllocatorPool& allocator_pool_;
    WireMessageDecoder decoder_;
    IncrementalReceiverFactory receiver_factory_;
    std::shared_ptr<const protocol::DecodedFrame> pending_frame_;
    std::unique_ptr<IncrementalReceiverInterface> inline_receiver_;
    std::array<std::uint8_t, 4> frame_length_prefix_;
    std::vector<std::uint8_t> frame_;
    // Retains length-prefix/frame offsets across WouldBlock.
};
```

`IncrementalReceiver` is created for one decoded message. Its constructor takes ownership of that message's inline-buffer
plan, so callers do not pass the plan again on retries or inspect it. It reads only the planned inline buffers and
preserves partial progress when it returns `WouldBlock`:

```cpp
class IncrementalReceiver final : public IncrementalReceiverInterface {
public:
    IncrementalReceiver(AllocatorPool& allocator_pool, InlineBufferPlan plan);
    ~IncrementalReceiver() override = default;

    // Empty plans complete immediately. EOF before all planned buffers arrive is Failed.
    [[nodiscard]] InlineBufferReceiveResult receive_next(socket::Socket& socket) override;

private:
    AllocatorPool& allocator_pool_; // Borrowed; Context outlives EventLoop.
    InlineBufferPlan plan_;
    std::shared_ptr<Allocator> current_message_allocator_;
    std::unique_ptr<ReceivedInlineBuffers> pending_inline_buffers_;
    // Retains inline-buffer index and byte offset.
};
```

`InboundMessageReceiver` receives a complete frame and asks the decoder to validate it and create an
`InlineBufferPlan`. It then invokes `receiver_factory_` with the allocator pool and the moved plan. The default factory
creates one `IncrementalReceiver` for that message; tests can inject a factory that returns a mock implementation of
`IncrementalReceiverInterface`. Its constructor acquires one allocator for the message, retains it while input is
incomplete, and uses it to allocate every inline buffer through its `arrow::MemoryPool` interface. It stores each
allocation as an `arrow::Buffer` in `ReceivedInlineBuffers`, in wire order. The collection keeps one optional
`std::shared_ptr<MessageBufferReleaser>` for the per-message allocator; it does not retain the `AllocatorPool` or an
`arrow::MemoryPool` handle. For a global-lifetime allocator, the owner is empty. Otherwise, the collection retains a
shared pointer converted from the current `Allocator`, keeping the same object alive while its Arrow pool buffers
still refer to it. This follows the [allocator-pool lifetime policy](allocator_pool_design.md#allocator-interfaces-and-buffer-release).

When `IncrementalReceiver::receive_next()` starts a non-empty plan, it creates the collection's lifetime owner once:

```cpp
IncrementalReceiver::IncrementalReceiver(AllocatorPool& pool, InlineBufferPlan plan)
    : allocator_pool_(pool), plan_(std::move(plan)), current_message_allocator_(pool.acquire()) {}

std::shared_ptr<MessageBufferReleaser> allocator_lifetime;
if (!pending_inline_buffers_) {
    if (!plan_.sizes.empty() && !allocator_pool_.allocators_have_global_lifetime()) {
        allocator_lifetime = current_message_allocator_;
    }
    pending_inline_buffers_ =
        std::make_unique<ReceivedInlineBuffers>(std::move(allocator_lifetime));
}
```

The collection declares its allocator owner before its buffer vector, so C++ destroys the buffers first and releases
the owner afterward. `ReceivedInlineBuffers` moves as a unit into the decoded message, keeping the allocator alive for
every buffer that depends on it. `arrow::Buffer` remains an internal transport type and does not appear in the public
Context or Call interfaces.

`receive_next()` uses the plan held by the reader, appends partial reads to `pending_inline_buffers_`, and retains them
on `WouldBlock`, returning no buffer collection. On completion, it moves the pending collection into
`completed_buffers` and then releases its current allocator reference. The completed collection retains the allocator
when needed. On failure, it destroys partial Arrow buffers while the reader still holds the current allocator, then
releases that allocator reference. An empty plan completes with an empty collection and no lifetime owner because it
has no buffers. `InboundMessageReceiver` creates the next reader only after the current message completes.

`WireMessageDecoder` owns protocol interpretation but performs no socket I/O. It verifies the complete frame, derives
the inline-buffer plan from its metadata, and constructs the typed message after the buffers arrive.

`receive_next()` is the orchestrator. It assembles a frame, decodes it, then creates the per-message reader from the
new plan. The frame and reader remain pending across calls until the inline buffers complete:

```cpp
InboundReceiveResult InboundMessageReceiver::receive_next(socket::Socket& socket) {
    if (!inline_receiver_) {
        if (auto result = receive_frame(socket)) return std::move(*result);
    }
    return receive_pending_message(socket);
}
```

`receive_frame()` retains prefix/frame progress if the socket would block. Once the frame is complete, it decodes the
frame and creates a reader that owns the returned plan. An empty optional means a valid frame and reader are ready:

```cpp
std::optional<InboundReceiveResult> InboundMessageReceiver::receive_frame(socket::Socket& socket) {
    if (auto result = read_frame_into_retained_storage(socket)) return result;

    auto decoded = decoder_.decode_frame(frame_);
    if (!decoded.plan) return failed(std::move(decoded.error));
    pending_frame_ = std::move(decoded.plan->frame);
    inline_receiver_ = receiver_factory_(allocator_pool_, std::move(decoded.plan->inline_buffers));
    reset_frame_read_state();
    return std::nullopt;
}
```

`read_frame_into_retained_storage()` returns an inbound result for `WouldBlock`, `PeerClosed`, or `Failed`; it returns no
result once it has a complete frame. `receive_pending_message()` retains the reader and decoded frame if inline buffer
reception would block. EOF during this phase is `Failed`, not `PeerClosed`:

```cpp
InboundReceiveResult InboundMessageReceiver::receive_pending_message(socket::Socket& socket) {
    auto result = inline_receiver_->receive_next(socket);
    if (result.status == InlineBufferReceiveResult::Status::WouldBlock) {
        return {InboundReceiveResult::Status::WouldBlock, std::nullopt, std::nullopt};
    }
    if (result.status == InlineBufferReceiveResult::Status::Failed) {
        inline_receiver_.reset();
        pending_frame_.reset();
        return {InboundReceiveResult::Status::Failed, std::nullopt, std::move(result.error)};
    }
    assert(result.status == InlineBufferReceiveResult::Status::Complete);
    assert(result.completed_buffers);

    auto decoded_message = decoder_.make_message(std::move(pending_frame_),
                                                std::move(*result.completed_buffers));
    inline_receiver_.reset();
    pending_frame_.reset();
    if (!decoded_message.message) {
        return {InboundReceiveResult::Status::Failed, std::nullopt, std::move(decoded_message.error)};
    }
    return {InboundReceiveResult::Status::MessageReady, std::move(decoded_message.message), std::nullopt};
}
```

`decode_frame()` checks the FlatBuffer structure, supported buffer transport, buffer count and lengths, and total
message-size constraints before the receiver allocates inline buffers. `make_message()` attaches those buffers to the
call or control view by moving the complete `ReceivedInlineBuffers` collection, so its allocator owner follows the
published `InboundMessage`. A frame with no inline buffers can be turned into a message immediately.

Frame EOF is `PeerClosed` only at a message boundary; EOF after any prefix or frame byte is `Failed`. The
`IncrementalReceiver` reports EOF before all planned inline buffers arrive as `Failed` as well. Each concrete reader
acquires one allocator at construction, including for an empty plan; it releases that allocator when the message
completes, while a non-global allocator remains alive through the buffer collection when the message has buffers.

`InboundMessageReceiver` retains frame read progress, the decoded frame, and the active per-message reader across calls.
`IncrementalReceiver` retries `EINTR`, returns `WouldBlock` for `EAGAIN` or `EWOULDBLOCK`, retains its private plan and
partial inline-buffer progress and storage between calls, and transfers completed buffers' release ownership with the
message. It does not expose the plan, read frame bytes, validate call ordering, or change call state.

`WireMessageDecoder` does not access the socket, and `InboundMessageReceiver` does not perform call scheduling. This
keeps protocol decoding separate from socket reads and call handling.

## Inbound call sequences

The [common inbound receive sequence](event_loop_receive_common_sequence.mmd) shows socket receive, frame assembly,
decoding, and call-order validation once for all inbound call messages.

![Common inbound receive and validation path](event_loop_receive_common_sequence.svg)

The following sequences start from that validation handoff and show opening-call registration, credit for an active
call, and call retirement. Each sequence links to its Mermaid source:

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
