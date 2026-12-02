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

`InboundMessageReceiver` owns `IncrementalReceiver` and `WireMessageDecoder` and hides their frame and inline-buffer
handoffs. The socket remains owned by `EventLoop` and is passed by reference. `receive_next()` returns at most one
wire-decoded message, or reports that the socket would block, has closed, or failed:

```cpp
enum class ReceiveStatus { Complete, WouldBlock, PeerClosed, Failed };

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

struct InlineBufferReceiveResult {
    enum class Status { Complete, WouldBlock, Failed };
    Status status;
    std::unique_ptr<ReceivedInlineBuffers> completed_buffers; // Set only for Complete.
    std::optional<ErrorInfo> error; // Set only for Failed.

    ~InlineBufferReceiveResult() = default;
    InlineBufferReceiveResult(InlineBufferReceiveResult&&) = default;
};

class InboundMessageReceiver final {
public:
    explicit InboundMessageReceiver(AllocatorPool& allocator_pool);

    InboundMessageReceiver(const InboundMessageReceiver&) = delete;
    InboundMessageReceiver& operator=(const InboundMessageReceiver&) = delete;
    InboundMessageReceiver(InboundMessageReceiver&&) = delete;
    InboundMessageReceiver& operator=(InboundMessageReceiver&&) = delete;

    [[nodiscard]] InboundReceiveResult receive_next(socket::Socket& socket);

private:
    [[nodiscard]] std::optional<InboundReceiveResult> receive_frame_plan(socket::Socket& socket);
    [[nodiscard]] InboundReceiveResult receive_pending_message(socket::Socket& socket);

    IncrementalReceiver receiver_;
    WireMessageDecoder decoder_;
    std::optional<DecodedFramePlan> pending_frame_plan_;
};
```

`IncrementalReceiver` owns transport progress only. It reads the 4-byte length prefix and frame bytes, then reads the
inline buffers requested by the decoder. Each operation preserves partial progress when it returns `WouldBlock`:

```cpp
class IncrementalReceiver final {
public:
    explicit IncrementalReceiver(AllocatorPool& allocator_pool);
    ~IncrementalReceiver() = default;

    // PeerClosed is reported only at a message boundary; EOF mid-message is Failed.
    [[nodiscard]] ReceiveStatus receive_frame(socket::Socket& socket, std::vector<std::uint8_t>& frame,
                                              ErrorInfo& error);
    // EOF while reading planned inline buffers is Failed.
    [[nodiscard]] InlineBufferReceiveResult receive_inline_buffers(socket::Socket& socket,
                                                                   const InlineBufferPlan& plan);

private:
    AllocatorPool& allocator_pool_; // Borrowed; Context outlives EventLoop.
    std::shared_ptr<Allocator> current_message_allocator_;
    std::unique_ptr<ReceivedInlineBuffers> pending_inline_buffers_;
    // Retains prefix/frame read offsets, then inline-buffer index and byte offset.
};
```

`InboundMessageReceiver` passes its `AllocatorPool` to `IncrementalReceiver` at construction. On the first byte of a new
frame, `IncrementalReceiver` acquires one allocator for that message, retains it while input is incomplete, and uses it
to allocate every inline buffer requested by the decoder through its `arrow::MemoryPool` interface. It stores each
allocation as an `arrow::Buffer` in `ReceivedInlineBuffers`, in wire order. The collection keeps one optional
`std::shared_ptr<MessageBufferReleaser>` for the per-message allocator; it does not retain the `AllocatorPool` or an
`arrow::MemoryPool` handle. For a global-lifetime allocator, the owner is empty. Otherwise, the collection retains a
shared pointer converted from the current `Allocator`, keeping the same object alive while its Arrow pool buffers
still refer to it. This follows the [allocator-pool lifetime policy](allocator_pool_design.md#allocator-interfaces-and-buffer-release).

When `receive_inline_buffers()` starts a plan, it creates the collection's lifetime owner once:

```cpp
std::shared_ptr<MessageBufferReleaser> allocator_lifetime;
if (!pending_inline_buffers_) {
    if (!plan.sizes.empty() && !allocator_pool_.allocators_have_global_lifetime()) {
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

`receive_inline_buffers()` must be called with the same plan until it completes. It appends partial reads to
`pending_inline_buffers_` and retains them on `WouldBlock`, returning no buffer collection. On completion, it moves the
pending collection into `completed_buffers` and then releases its current allocator reference. The completed
collection retains the allocator when needed. On failure, it destroys partial Arrow buffers while the receiver still
holds the current allocator, then releases that allocator reference. An empty plan completes with an empty collection
and releases the allocator; no lifetime owner is needed because the collection has no buffers. A new frame may be read
only after the current message's inline buffers are complete.

`WireMessageDecoder` owns protocol interpretation but performs no socket I/O. It verifies the complete frame, derives
the inline-buffer plan from its metadata, and constructs the typed message after the buffers arrive:

```cpp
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
        DecodedFramePlan plan, ReceivedInlineBuffers buffers) const;
};
```

`receive_next()` is the orchestrator. It acquires a frame plan only when one is not already pending, then completes the
pending message:

```cpp
InboundReceiveResult InboundMessageReceiver::receive_next(socket::Socket& socket) {
    if (!pending_frame_plan_) {
        if (auto result = receive_frame_plan(socket)) return std::move(*result);
    }
    return receive_pending_message(socket);
}
```

`receive_frame_plan()` returns a result when the socket has not provided a complete frame or decoding fails. An empty
optional means it stored a valid plan and `receive_next()` can continue:

```cpp
std::optional<InboundReceiveResult> InboundMessageReceiver::receive_frame_plan(socket::Socket& socket) {
    std::vector<std::uint8_t> frame;
    ErrorInfo error;
    const auto status = receiver_.receive_frame(socket, frame, error);
    if (status == ReceiveStatus::WouldBlock) {
        return InboundReceiveResult{InboundReceiveResult::Status::WouldBlock, std::nullopt, std::nullopt};
    }
    if (status == ReceiveStatus::PeerClosed) {
        return InboundReceiveResult{InboundReceiveResult::Status::PeerClosed, std::nullopt, std::nullopt};
    }
    if (status == ReceiveStatus::Failed) {
        return InboundReceiveResult{InboundReceiveResult::Status::Failed, std::nullopt, std::move(error)};
    }
    assert(status == ReceiveStatus::Complete);

    auto decoded_frame = decoder_.decode_frame(frame);
    if (!decoded_frame.plan) {
        return InboundReceiveResult{InboundReceiveResult::Status::Failed, std::nullopt,
                                    std::move(decoded_frame.error)};
    }
    pending_frame_plan_ = std::move(decoded_frame.plan);
    return std::nullopt;
}
```

`receive_pending_message()` retains the plan if inline-buffer reception would block. The incremental receiver reports
EOF during this phase as `Failed`, not `PeerClosed`:

```cpp
InboundReceiveResult InboundMessageReceiver::receive_pending_message(socket::Socket& socket) {
    auto result = receiver_.receive_inline_buffers(socket, pending_frame_plan_->inline_buffers);
    if (result.status == InlineBufferReceiveResult::Status::WouldBlock) {
        return {InboundReceiveResult::Status::WouldBlock, std::nullopt, std::nullopt};
    }
    if (result.status == InlineBufferReceiveResult::Status::Failed) {
        pending_frame_plan_.reset();
        return {InboundReceiveResult::Status::Failed, std::nullopt, std::move(result.error)};
    }
    assert(result.status == InlineBufferReceiveResult::Status::Complete);
    assert(result.completed_buffers);

    auto decoded_message = decoder_.make_message(std::move(*pending_frame_plan_),
                                                std::move(*result.completed_buffers));
    pending_frame_plan_.reset();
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

`InboundMessageReceiver` retains `pending_frame_plan_` across calls until the inline buffers are complete. It passes the
same plan to `receive_inline_buffers()` on each retry, then clears the pending plan after constructing the message.
`IncrementalReceiver` retries `EINTR`, returns `WouldBlock` for `EAGAIN` or `EWOULDBLOCK`, retains partial frame and
inline-buffer progress and storage between calls, and transfers completed buffers' release ownership with the message.
It does not validate call ordering or change call state.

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
