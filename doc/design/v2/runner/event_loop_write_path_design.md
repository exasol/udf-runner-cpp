# EventLoop Write Path Design

This document describes outbound message admission, selection, encoding, and transmission. Shared EventLoop state and
readiness orchestration are described in the [design overview](event_loop_design_overview.md). The low-level protocol
and data-stream rules linked there remain authoritative for wire behavior.

![EventLoop sending components](event_loop_sending_components.svg)

[Mermaid source](event_loop_sending_components.mmd)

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
send eligibility and transfers the optional record batch to `RecordBatchSendQueueInterface`. The helper names below
are illustrative; they represent move-out operations on the accepted builder and `CallMessage`:

```cpp
void CallOutboundState::admit(OutboundMessage&& outbound) {
    auto builder = take_call_builder(std::move(outbound));
    CallMessage message = std::move(*builder).take_message();
    // Split pending controls (OpenCall, DataSchema, Payloads, Reset,
    // next_send_budget_in_bytes, nonterminal Error) from terminal controls
    // (CloseCall with terminal Error), state updates, and the optional batch.
    CallMessageParts parts = split_for_outbound(std::move(message));

    if (parts.record_batch) {
        RecordBatchWrapper batch(std::move(*parts.record_batch));
        send_queue_->enqueue_batch(std::move(batch), parts.batch_metadata.total_bytes,
                                   parts.batch_metadata.consumed_budget,
                                   parts.batch_metadata.is_end_of_group);
    }

    apply_state_updates(std::move(parts.state_updates));
    append_nonempty(pending_controls_, std::move(parts.pending_controls));
    append_nonempty(terminal_controls_, std::move(parts.terminal_controls));
}

void CallOutboundState::append_nonempty(std::deque<CallMessage>& queue,
                                        std::vector<CallMessage>&& fragments) {
    for (CallMessage& fragment : fragments) {
        if (!fragment.empty()) {
            queue.push_back(std::move(fragment));
        }
    }
}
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

## Close, failure, and ownership

A selected frame already owned by `ActiveTransmission` keeps its buffers until its write completes or the loop aborts.

`CloseConnection` is the last accepted connection message. The selector makes it eligible only after its call states
report no pending work. Because `EventLoop` asks for another selection only after the active transmission completes,
the close cannot pass an active frame. While it waits, the selector continues to serve ready calls despite stream-0
priority. Once the close frame completes, the loop sends no ordinary traffic and waits for the peer's close message to
complete the exchange.

Conversion, slicing, or encoding failure stores the loop's first terminal error. The loop stops ordinary socket
work and releases unselected controls, batches, and active owners. A selected message is not retried after an encoder
failure because the connection is terminal; successful encoding transfers buffer ownership to
`ActiveTransmission`.

An active transmission owns its encoded buffers until completion or abort, and another message is selected only after
that transmission completes.

## EventLoop outbound dispatch helpers

The overview calls these private helpers after inbound processing. Outbound queue admission precedes transmission:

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
