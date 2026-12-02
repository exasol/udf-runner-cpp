# EventLoop Implementation Design

## Scope and dependency assumptions

This design addresses [#160](https://github.com/exasol/udf-runner-cpp/issues/160). It describes the intended
implementation beneath the [background-thread contract](background_thread_design.md). The scheduler owns readiness
waits; `EventLoop` owns transport progress. The existing implementation and the two dependency PRs do not yet provide
all of the interfaces sketched here.

The dependency baseline is [PR #130](https://github.com/exasol/udf-runner-cpp/pull/130) at `ecdd6e0`, including its
review comments through November 30, 2026, and
[PR #147](https://github.com/exasol/udf-runner-cpp/pull/147) at `5b487d7`.
The design uses these integration assumptions:

- Context receives unsliced record batches and computes the total serialized buffer size by summing column-buffer
  sizes. Context sends that total and its consumed admission budget with the batch. It does not scan rows or pass a
  `row_buffer_bytes` vector. `RecordBatchSendQueue` computes row sizes while selecting slices, as requested in
  [the row-sizing review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740417035) and
  [the unsliced-input review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740648156).
- Batch ownership crosses the queue through `ArrowArrayWrapper`, then through `RecordBatchWrapper` internally,
  following [the wrapper review](https://github.com/exasol/udf-runner-cpp/pull/130#discussion_r4740365757).
- Both wrappers keep `MessageBufferReleaser` alive for their owned buffers. This is the agreed assumption for #147;
  its current `MemoryPoolOwner` sketch is not the final ownership shape used here. Conversions remain free functions
  in the Arrow bridge, and the core API exposes no Arrow C++ symbols.

The [low-level protocol](../protocol/low_level/protocol.md) and
[data-stream rules](../protocol/low_level/data_stream.md) remain authoritative for wire behavior. Frame-size limits,
first-batch credit exceptions, schema order, and close semantics come from those documents. Scheduling and lifetime
choices below are runner implementation policy.

## Transport components

`EventLoop` coordinates seven scheduler-side components. `InboundMessageReceiver` composes incremental socket receive
and decoding; the outbound encoder converts selected messages without doing socket I/O:

| Component | Responsibility | Owns |
| --- | --- | --- |
| `OutboundMessageSelector` | Prioritizes stream 0, then chooses a ready call and delegates its message choice through `CallOutboundStateInterface` | Stream-0 control FIFO, `SendReadyCallQueue`, and per-call interface objects |
| `CallOutboundState` | Chooses the next control message or batch slice for one call | Outbound schema, pending controls, and one `RecordBatchSendQueueInterface` |
| `WireMessageEncoder` | Encodes a selected `ControlMessage`, `CallMessage`, or `RecordBatchSlice` into one complete wire transmission | Temporary conversion state; transfers encoded storage and buffer owners to `ActiveTransmission` |
| `ActiveTransmission` | Continues a partially written wire transmission | Length prefix, serialized frame, inline-buffer owners, segment index, and byte offset |
| `InboundMessageReceiver` | Coordinates frame reception, wire verification, inline-buffer reception, and message construction | `IncrementalReceiver`, `WireMessageDecoder`, and pending decoded frame plan |
| `IncrementalReceiver` | Reads framed bytes and planned inline buffers from the socket | `AllocatorPool` reference, partial frame and buffer progress, current message allocator, and partially received inline buffers |
| `WireMessageDecoder` | Verifies frame metadata, plans inline buffers, and creates typed inbound messages | No socket state; owns only temporary protocol-decoding state |

### Sending

![EventLoop sending components](event_loop_sending_components.svg)

[Mermaid source](event_loop_sending_components.mmd)

### Receiving

![EventLoop receiving components](event_loop_receiving_components.svg)

[Mermaid source](event_loop_receiving_components.mmd)

#### `InboundMessageReceiver`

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

class ReceivedInlineBuffers; // Ordered buffers that own their allocator-backed storage.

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

    ~InlineBufferReceiveResult(); // Defined where ReceivedInlineBuffers is complete.
    InlineBufferReceiveResult(InlineBufferReceiveResult&&);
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
    ~IncrementalReceiver(); // Defined where ReceivedInlineBuffers is complete.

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
to allocate the inline buffers requested by the decoder. The allocator is an internal detail of the receiver and is
not passed into `receive_inline_buffers()`. `ReceivedInlineBuffers` is an ordered, owning collection of those buffers.
`receive_inline_buffers()` must be called with the same plan until it completes. It appends partial reads to
`pending_inline_buffers_` and retains them on `WouldBlock`, returning no buffer collection. On completion, it moves the
pending collection and its buffer release ownership into `completed_buffers`, then releases its current allocator. On
failure it discards partial buffers and releases the allocator. An empty plan completes with an empty buffer collection
and still releases the allocator. A new frame may be read only after the current message's inline buffers are complete.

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
call or control view so their ownership follows the published `InboundMessage`. A frame with no inline buffers can be
turned into a message immediately.

`InboundMessageReceiver` retains `pending_frame_plan_` across calls until the inline buffers are complete. It passes the
same plan to `receive_inline_buffers()` on each retry, then clears the pending plan after constructing the message.
`IncrementalReceiver` retries `EINTR`, returns `WouldBlock` for `EAGAIN` or `EWOULDBLOCK`, retains partial frame and
inline-buffer progress and storage between calls, and transfers completed buffers' release ownership with the message.
It does not validate call ordering or change call state.

The diagrams split data flow at the socket. `EventLoop` invokes the selector and owns `ActiveTransmission`. The
selector chooses a call and asks its `CallOutboundStateInterface` for a message. `EventLoop` receives only the
selected message and passes it to the encoder. On receive, `EventLoop` asks `InboundMessageReceiver` for one decoded
message at a time; that component hides the interaction between `IncrementalReceiver` and `WireMessageDecoder`.

`CallOutboundState` may let a queued control message pass unsent batch slices of its call. `EventLoop` selects again
only after the active transmission finishes, so it never interleaves bytes from two frames. `WireMessageDecoder` does
not access the socket, and `InboundMessageReceiver` does not perform call scheduling. This separation makes socket
operations independent of message selection.

## State and thread access

An event loop serves one connection. Its scheduler-side state has one active executor at a time, including under a
future thread-pool scheduler. Context-facing operations run concurrently on the single Context thread. Neither side
reads the other's mutable transport or dispatch state directly.

| State | Owner and access |
| --- | --- |
| Connected nonblocking `socket::Socket` | Loop; scheduler thread only |
| `InboundMessageReceiver`, `IncrementalReceiver`, and `WireMessageDecoder` | Loop; scheduler thread only |
| `OutboundMessageSelector` and its `CallOutboundState` instances | Loop; scheduler thread only |
| `WireMessageEncoder` and `ActiveTransmission` | Loop; scheduler thread only |
| Outbound waitable SPSC queue | Context produces; scheduler consumes |
| Inbound blocking SPSC queue | Scheduler produces; Context consumes |
| Staged inbound message and observed terminal result | Loop's Context-facing endpoint; Context thread only |
| Allocator pool | Context owns it and keeps it alive until loop execution has ended |

`BackgroundThreadImpl` forwards Context-facing calls; staging belongs to the loop's Context-facing endpoint so direct
pool scheduling has identical behavior. It is not shared with the scheduler-side `InboundMessageReceiver`.

Per-call transport state consists of selector-owned `CallOutboundState` and loop-owned inbound schema state. It holds
no worker `Call` object. `EventLoop` accesses outbound state only through `OutboundMessageSelector`.
Context retains the authoritative worker-facing registry and stream validation described in
[stream management](stream_management.md). Transport state
is created for a locally accepted opening message or a validated peer opening message and is retired on close. Late
frames are still fully consumed to preserve framing, but do not recreate retired transport state or replenish its
credit.

## OutboundMessageSelector and SendReadyCallQueue

`EventLoop` owns `OutboundMessageSelector`. The selector owns the stream-0 control FIFO and one
`CallOutboundStateInterface` object for each active nonzero call; it hides both from `EventLoop`. For a nonzero
stream, its selection algorithm chooses a ready call ID and that call's state chooses its message. The selector
returns a `SelectedOutbound` variant containing a `ControlMessage`, `CallMessage`, or `RecordBatchSlice` to
`EventLoop`, which passes it to `WireMessageEncoder` and owns the resulting `ActiveTransmission`. The loop finishes
that transmission before selecting again. Each alternative carries its stream ID, including the per-call queue's
ID on `RecordBatchSlice`.

### CallOutboundState

`CallOutboundState` is a separate scheduler-side class implementing `CallOutboundStateInterface`. It owns one call's
outbound schema, a FIFO of pending call-control fragments, one `RecordBatchSendQueueInterface`, and local close
state. The send queue owns the pending batches and all slicing progress. The selector does not inspect these fields
or make per-call control-versus-batch choices.

The selector stores an accepted stream-0 builder in its own FIFO. It routes an accepted call builder by its bound
stream ID to that call's state. The concrete opening and ordinary call builder implementations provide the internal
`take_message() &&` operation; worker-facing builder interfaces do not change. The send queue owns peer credit, batch
debt, the first-batch credit exemption, all batch slicing progress, and row-aligned slicing; it computes row sizes
when selecting a slice, as assumed from
[PR #130](https://github.com/exasol/udf-runner-cpp/pull/130). The wrappers retain their buffer releaser through
queueing, encoding, and partial writes.

`CallOutboundState::admit()` moves the built message into scheduler-owned state. It divides control fields by their
send eligibility and transfers the optional record batch to `RecordBatchSendQueueInterface`:

```text
CallOutboundState::admit(accepted_builder, batch_metadata):
    message = move accepted_builder.take_message()
    parts = split message into pending controls, terminal controls, state updates, and optional batch:
        pending_controls: OpenCall, DataSchema, Payloads, Reset,
                          next_send_budget_in_bytes, nonterminal Error
        terminal_controls: CloseCall with terminal Error

    if parts.batch exists:
        wrapped_batch = RecordBatchWrapper(move parts.batch)
        send_queue.enqueue_batch(wrapped_batch, batch_metadata.total_bytes,
                                 batch_metadata.consumed_budget,
                                 batch_metadata.is_end_of_group)

    update outbound schema and local close state from parts.state_updates
    append each nonempty fragment to its FIFO, preserving admission order
```

`pending_controls` and `terminal_controls` are separate `std::deque<CallMessage>` queues. Every pending control is
selected before the next batch slice; this naturally places `OpenCall` and `DataSchema` before the first slice.
Terminal controls are selected only after `pending_controls` and the send queue are empty. Each fragment retains the
original stream ID, and empty fragments are omitted. The selector moves each accepted stream-0 builder's internal
`ControlMessage` into its FIFO; `SendReadyCallQueue` stores only call IDs and membership bookkeeping.

`OutboundMessageSelector::admit()` moves stream-0 messages into its control FIFO or routes call messages to their
active state, then marks the call ready when appropriate. An accepted local opening builder registers its call
state before the selector admits that builder. A message for a call ID whose state was already retired is
debug-logged and discarded; admission does not recreate the state. Admission and
`RecordBatchSendQueueInterface::enqueue_batch()` are infallible for Context-accepted messages.

The selector delegates verified peer credit to the appropriate state's `add_peer_credit()`. The state passes the
grant to `RecordBatchSendQueueInterface::add_send_budget()` and returns the debt-reconciled allowance through the
selector. `EventLoop` publishes that allowance to Context with the corresponding inbound message. It ignores credit
for a retired call. `available_budget()` is an admission-accounting value, not a send-readiness test. The
[data-stream rules](../protocol/low_level/data_stream.md#send-budget-and-resetrow_id) govern credit and the first
batch; [stream management](stream_management.md) governs call identity.

`CallOutboundState::next_message(max_frame_buffer_bytes)` makes every per-call message choice. It preserves FIFO
order within each control queue and relies on `RecordBatchSendQueueInterface` to preserve logical batch order. It
selects `pending_controls` before requesting a batch slice, then selects `terminal_controls` only when
`send_queue.empty()` is true. One accepted composite builder may therefore produce multiple frames and peer-visible
views without the call state tracking slice boundaries. These choices respect the
[wire close rules](../protocol/low_level/protocol.md#close-semantics).

`has_candidate()` means the state can produce a message now. It controls whether the selector places the call in the
ready queue. A pending control or sendable batch makes it true; a terminal control does so only after the send queue
is empty. New peer credit can make a blocked batch sendable. A credit-blocked batch alone does not make it true.
`next_message()` calls the queue's `dequeue_slice()` only when selecting a batch; if that returns no slice, the state
is not currently a candidate. `has_pending_work()` means the state still owns any unsent control or batch, including
a credit-blocked batch. It is used by the selector's `CloseConnection` barrier, not for ready-queue scheduling. The
two queries answer different questions: sendable now versus anything left to drain.

Because pending controls take priority over batch slices within one call, a continuous stream of such controls can
delay that call's batches. Other ready calls still receive their round-robin turns.

`EventLoop` does not request another selection while an `ActiveTransmission` exists. It first completes that frame,
then calls `OutboundMessageSelector::next()`. Therefore, when `send_queue.empty()` becomes true after selecting the
last slice, the selector cannot select the following `CloseCall` until that slice's active transmission has
completed. The selector does not need to observe or track active transmission state.

### Choosing the next call

The selector creates and owns each `CallOutboundStateInterface` through an injected factory. The production factory
creates `CallOutboundState`; selector tests inject mock states. An accepted local opening builder registers its
state during selector admission. For an inbound call, `EventLoop` registers the state after validating a new
`OpenCall` and before applying credit from that message. `retire_call(stream_id)` removes the ready entry and
destroys the state on `CloseCall`; the selector stores only active states. The factory closes over construction
dependencies, so `EventLoop` neither creates nor receives a `CallOutboundState` reference.

`SendReadyCallQueue` is a FIFO of IDs with at most one entry per call. Selector admission and credit delegation mark
an affected call ready. `next(max_frame_buffer_bytes)` first selects the front stream-0 control, if one is eligible.
Otherwise it pops call IDs until a state reports `has_candidate()`, invokes that state's
`next_message(max_frame_buffer_bytes)`, and returns its `SelectedOutbound` variant. A call state returns only the
`CallMessage` or `RecordBatchSlice` alternatives; the selector returns `ControlMessage` for stream-0 selections. It
does not inspect call-control fragments or call `RecordBatchSendQueueInterface`. After a selected call message it
requeues the call at the tail if its state still has a candidate. A state that returns no message because it is
blocked is not requeued until new work or credit arrives. Each call receives one frame opportunity per visit, and a
selection attempt examines no more call IDs than were ready when it began.

The stream-0 FIFO has priority over ready calls, except that its front `CloseConnection` waits for all previously
accepted call work. The selector checks `has_pending_work()` on its call states for that barrier and continues to
serve ready calls while it waits. The event loop requests that selection only when the active transmission is
complete. Sustained ordinary stream-0 traffic can delay calls.
A call-7 batch B blocked on credit does not prevent that call's later independent `Reset` R from being selected by
`CallOutboundState`; after credit arrives, B's next slice becomes selectable. If calls 7 and 9 remain ready, the
selector alternates their IDs while stream 0 is empty. `ActiveTransmission` finishes each selected frame before the
loop asks the selector for another message.

The outbound sequences separate local call setup, later message admission, and message selection:

**Enqueue an opening call** ([Mermaid source](event_loop_outbound_open_call_sequence.mmd)) registers the call before
admitting its opening builder.

![Enqueue an opening call](event_loop_outbound_open_call_sequence.svg)

**Enqueue a later call message** ([Mermaid source](event_loop_outbound_call_message_sequence.mmd)) routes it to the
registered call state.

![Enqueue a later call message](event_loop_outbound_call_message_sequence.svg)

**Select the next outbound message** ([Mermaid source](event_loop_outbound_next_sequence.mmd)) shows stream-0 priority,
call selection, encoding, and transmission.

![Select and transmit the next outbound message](event_loop_outbound_next_sequence.svg)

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

The sketch shows the ownership and test seam. Concrete accepted builders transfer their internal message values to
the selector or `CallOutboundState`. `CallMessage` fragments contain no record batch. Each per-call send queue is
configured with its stream ID and includes that ID in every `RecordBatchSlice`; the selected slice carries the
`RecordBatchWrapper` and group-end flag, while the queue retains byte accounting internally. The wrapper-based
batch type follows the PR #130/#147 integration assumptions; omitted field accessors and constructors do not change
these ownership boundaries.

```cpp
class CallMessageBuilderImpl {
public:
    CallMessage take_message() &&;
};

class OpeningCallMessageBuilderImpl {
public:
    CallMessage take_message() &&;
};

class ControlMessageBuilderImpl {
public:
    ControlMessage take_message() &&;
};

// CallMessage exposes move-out accessors for its fields; CallOutboundState chooses
// which fields to place together in each control-only fragment.

struct RecordBatchSlice {
    std::uint64_t stream_id;
    RecordBatchWrapper record_batch;
    bool is_end_of_group;
};

class RecordBatchSendQueueInterface {
public:
    // Construct one send queue per call, configured with that call's stream ID.
    explicit RecordBatchSendQueueInterface(std::uint64_t stream_id);
    virtual void enqueue_batch(RecordBatchWrapper&& batch, std::uint64_t total_bytes,
                               std::uint64_t consumed_budget, bool is_end_of_group) = 0;
    virtual std::uint32_t add_send_budget(std::uint32_t bytes) noexcept = 0;
    virtual std::optional<RecordBatchSlice> dequeue_slice(std::uint64_t max_frame_buffer_bytes) = 0;
    virtual bool empty() const noexcept = 0;

protected:
    std::uint64_t stream_id_;
};

using SelectedOutbound = std::variant<ControlMessage, CallMessage, RecordBatchSlice>;

class CallOutboundStateInterface {
public:
    virtual ~CallOutboundStateInterface() = default;
    virtual void admit(OutboundMessage&& message) = 0;
    virtual std::uint32_t add_peer_credit(std::uint32_t bytes) = 0;
    virtual bool has_candidate() const noexcept = 0;
    virtual bool has_pending_work() const noexcept = 0;
    // Returns only CallMessage or RecordBatchSlice alternatives.
    virtual std::optional<SelectedOutbound> next_message(std::uint64_t max_frame_buffer_bytes) = 0;
};

class CallOutboundState final : public CallOutboundStateInterface {
public:
    void admit(OutboundMessage&& message) override;
    std::uint32_t add_peer_credit(std::uint32_t bytes) override;
    bool has_candidate() const noexcept override;
    bool has_pending_work() const noexcept override;
    std::optional<SelectedOutbound> next_message(std::uint64_t max_frame_buffer_bytes) override;

private:
    std::unique_ptr<RecordBatchSendQueueInterface> send_queue_;
    std::deque<CallMessage> pending_controls_;
    std::deque<CallMessage> terminal_controls_;
    // Outbound schema, readiness hint, and close state.
};

using CallOutboundStateFactory =
    std::function<std::unique_ptr<CallOutboundStateInterface>(std::uint64_t stream_id)>;

class OutboundMessageSelector {
public:
    explicit OutboundMessageSelector(CallOutboundStateFactory make_call_state);
    void register_call(std::uint64_t stream_id);
    void admit(OutboundMessage&& message);
    std::uint32_t add_peer_credit(std::uint64_t stream_id, std::uint32_t bytes);
    std::optional<SelectedOutbound> next(std::uint64_t max_frame_buffer_bytes);
    void retire_call(std::uint64_t stream_id);

private:
    bool has_pending_call_work() const noexcept;
    CallOutboundStateFactory make_call_state_;
    std::unordered_map<std::uint64_t, std::unique_ptr<CallOutboundStateInterface>> calls_;
    std::deque<ControlMessage> stream_zero_controls_;
    SendReadyCallQueue ready_calls_;
};

class EventLoop {
    OutboundMessageSelector selector_; // owns all outbound call and stream-0 state
    // Encoder and ActiveTransmission.
};
```

Selector tests provide a factory returning mock `CallOutboundStateInterface` objects to a real selector. They verify
stream-0 priority, the `CloseConnection` barrier, round-robin order, duplicate-ready suppression, blocked candidates,
retirement, and that `next_message()` is invoked only on the selected mock. Separate `CallOutboundState` tests use a
stateful send-queue fake to check credit blocking, pending-control priority over batch slices, standalone
schema-before-batch ordering, close-after-queue-drain behavior, splitting mixed `CallMessage` values, and move-only
ownership of each control fragment and batch.

### Close, failure, and ownership

A verified peer `CloseCall` makes the selector retire that call's state, dropping its unsent controls and batches.
Later credit for the retired ID is ignored and does not recreate it. A selected frame already owned by
`ActiveTransmission` keeps its buffers until its write completes or the loop aborts.

`CloseConnection` is the last accepted connection message. The selector makes it eligible only after its call states
report no pending work. Because `EventLoop` asks for another selection only after the active transmission completes,
the close cannot pass an active frame. While it waits, the selector continues to serve ready calls despite stream-0
priority. Once the close frame completes, the loop sends no ordinary traffic and waits for the peer's close message to
complete the exchange.

Conversion, slicing, or encoding failure stores the loop's first terminal error. The loop stops ordinary socket
work and releases unselected controls, batches, and active owners. A selected message is not retried after an encoder
failure because the connection is terminal; successful encoding transfers buffer ownership to
`ActiveTransmission`.

## EventLoop readiness methods

Descriptor tokens distinguish the socket and outbound notification. Registrations use level-triggered readiness.
Tokens remain stable for the loop's lifetime; the scheduler removes registrations before releasing their descriptors.
The loop retains the socket object until this removal, even after transport shutdown. Connection shutdown enters
through the outbound queue as `CloseConnection`; there is no separate shutdown request or notification descriptor.

### `descriptor_snapshot()`

The socket stays registered for reads and terminal events. Writable interest is present only while an encoded
transmission has bytes remaining. The outbound queue notification descriptor uses a stable token for the loop's
lifetime.

```cpp
std::vector<WaitableDescriptor> EventLoop::descriptor_snapshot() const {
    auto socket_interest = EpollInterest::Readable | EpollInterest::Error | EpollInterest::Hangup;
    if (active_transmission_.has_pending_bytes()) {
        socket_interest |= EpollInterest::Writable;
    }

    return {
        {socket_.file_descriptor(), socket_interest, SocketToken},
        {outbound_queue_.notification_fd(), EpollInterest::Readable, OutboundToken},
    };
}
```

### `dispatch_ready_events(events)`

The event loop handles terminal socket errors before ordinary work. When read and outbound readiness arrive together, it
publishes complete inbound messages before admitting outbound messages. It reads until `InboundMessageReceiver`
returns `WouldBlock`; continuous readable input can delay outbound work. The write phase remains bounded. The helpers
below are private implementation details; they do not change the three public readiness methods.

```cpp
void EventLoop::dispatch_ready_events(std::span<const EpollReadyEvent> events) {
    const auto ready = classify_by_stable_token(events);

    if (ready.socket_error && socket_.has_fatal_error()) {
        store_first_error(socket_.error_info());
    }

    if (!has_terminal_error() && (ready.socket_readable || ready.socket_hangup)) {
        receive_inbound_until_block_or_terminal();
    }

    admit_outbound_messages(ready.outbound_notification);
    write_outbound_until_would_block(ready.socket_writable);
    finish_dispatch();
}
```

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

`admit_outbound_messages()` drains the eventfd when reported ready, then admits all queued messages until the queue is
empty or a terminal error is stored:

```cpp
void EventLoop::admit_outbound_messages(bool notification_ready) {
    if (notification_ready) drain_outbound_notification_until_would_block();
    OutboundMessage message;
    while (!has_terminal_error() && outbound_queue_.try_dequeue(message)) {
        selector_.admit(std::move(message));
    }
}
```

`write_outbound_until_would_block()` may select and immediately try a new transmission without socket-writable
readiness. An already active transmission is continued only when the socket was reported writable. It writes the active
frame to completion before selecting the next message, and continues until the socket would block, no message is
selectable, or an error is stored. The selector provides per-call round-robin fairness; there is no separate
per-dispatch write budget:

```cpp
void EventLoop::write_outbound_until_would_block(bool socket_writable) {
    auto may_write = socket_writable;

    while (!has_terminal_error()) {
        if (!active_transmission_ && may_select_outbound()) {
            auto selected = selector_.next(max_frame_buffer_bytes_);
            if (!selected) break;
            active_transmission_ = encoder_.encode(std::move(*selected));
            if (!active_transmission_) {
                store_first_error(encoder_.error_info());
                break;
            }
            may_write = true; // Try the first nonblocking write immediately.
        }
        if (!active_transmission_) break;
        if (!may_write) break;

        const auto result = active_transmission_->continue_write(socket_);
        if (result.is_interrupted()) continue;
        if (result.would_block()) break;
        if (result.is_error()) {
            store_first_error(result.error_info());
            break;
        }
        if (result.is_complete()) {
            active_transmission_.reset();
            may_write = true; // A following frame can start only after this one completes.
        }
    }
}
```

Dispatch finalization publishes terminal errors, stops after the close exchange completes, and rechecks deadlines and
outbound work:

```cpp
void EventLoop::finish_dispatch() {
    if (has_terminal_error()) publish_first_terminal_result_and_stop_ordinary_io();
    if (peer_close_received_ && close_exchange_is_complete()) stop_connection_io();
    recheck_transport_deadlines_and_outbound_work();
}
```

`InboundMessageReceiver` owns incomplete frame and inline-buffer progress across dispatches. Each call to
`receive_next(socket)` returns at most one decoded message. It retries `EINTR`, returns `WouldBlock` for `EAGAIN` or
`EWOULDBLOCK`, and returns `PeerClosed` only after consuming available bytes at a frame boundary; EOF in a partial
message is a failure. EventLoop validates and handles each returned message before asking for the next, so an inbound
`OpenCall` registers selector state before its credit is applied, and `CloseCall` retires state before publication.
An active transmission owns its encoded buffers until completion or abort, and another message is selected only after
that transmission completes.

### `get_next_deadline()`

The scheduler uses this absolute steady-clock deadline to bound its next readiness wait. The loop returns the earliest
active transport deadline, or no deadline when none exists. A `CloseConnection` message initiates shutdown through the
outbound queue; it does not add a separate shutdown deadline.

```cpp
std::optional<Clock::time_point> EventLoop::get_next_deadline() const {
    return transport_deadlines_.next();
}
```
