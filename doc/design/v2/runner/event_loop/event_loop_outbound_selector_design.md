# EventLoop Outbound Selector Design

## Context and goals

### Purpose and scope
This document specifies the concrete outbound selector and its per-call state. The selector contract
(`OutboundMessageSelectorInterface`, `SelectedOutbound`, and `RecordBatchSlice`) is defined in the
[EventLoop write path design](event_loop_write_path_design.md#outboundmessageselectorinterface). Shared EventLoop state
and readiness orchestration are described in the [design overview](event_loop_design_overview.md#state-and-thread-access). The low-level
protocol and data-stream rules linked here remain authoritative for wire behavior.


## Constraints and strategy

### Governing constraints
The low-level protocol defines wire order and send-budget rules. The selector chooses only among admitted messages and
uses the configured batch-slice limit independently of the protocol frame limit.

## Structure

### Selector components

| Component | Responsibility | Owns |
| --- | --- | --- |
| `OutboundMessageSelector` | Admits outbound messages, delegates peer credit, manages call-state lifetime, and selects the next message | Stream-0 control FIFO, active call-state map, and `SendReadyCallQueue` |
| `CallOutboundStateFactory` | Creates each call's state with its stream ID and configured slice limit | Captured call-state construction dependencies |
| `CallOutboundStateInterface` | Defines per-call admission, credit, readiness, and next-message operations | Configured record-batch slice limit |
| `CallOutboundState` | Chooses one call's next control message or record-batch slice | Outbound schema, pending controls, close state, and one `RecordBatchSendQueueInterface` |
| `SendReadyCallQueue` | Queues call IDs that may have a selectable message, without duplicate entries | FIFO of ready call IDs |
| `RecordBatchSendQueueInterface` | Owns pending batches, peer send-budget accounting, and row-aligned slicing progress for one call | Queued batches and slicing/accounting state |

### CallOutboundState

`CallOutboundState` is a separate scheduler-side class implementing `CallOutboundStateInterface`. It owns one call's
outbound schema, a FIFO of pending call-control fragments, one `RecordBatchSendQueueInterface`, and local close
state. The send queue owns the pending batches and all slicing progress. The selector does not inspect these fields or
make per-call control-versus-batch choices.

The concrete opening and ordinary call builder implementations provide the internal `take_message() &&` operation;
worker-facing builder interfaces do not change. The send queue owns peer credit, batch debt, the first-batch credit
exemption, all batch slicing progress, and row-aligned slicing; it computes row sizes when selecting a slice, as
assumed from [PR #130](https://github.com/exasol/udf-runner-cpp/pull/130). The wrappers retain their buffer releaser
through queueing, encoding, and partial writes.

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
original stream ID, and empty fragments are omitted.

`CallOutboundState::next_message()` makes every per-call message choice. It preserves FIFO order within each control
queue and relies on `RecordBatchSendQueueInterface` to preserve logical batch order. It selects `pending_controls`
before requesting a batch slice with its stored `max_record_batch_slice_bytes`, then selects `terminal_controls` only
when `send_queue.empty()` is true. One accepted composite builder may therefore produce multiple frames and
peer-visible views without the call state tracking slice boundaries. These choices respect the
[wire close rules](../../protocol/low_level/protocol.md#close-semantics).

The sketch shows call-state ownership and the send-queue seam. Concrete accepted builders transfer their internal
message values to `CallOutboundState`. `CallMessage` fragments contain no record batch. Each per-call send queue is
configured with its stream ID and includes that ID in every `RecordBatchSlice`; the selected slice carries the
`RecordBatchWrapper` and group-end flag, while the queue retains byte accounting internally. The wrapper-based batch
type follows the PR #130/#147 integration assumptions; omitted field accessors and constructors do not change these
ownership boundaries.

```cpp
class CallMessageBuilderImpl {
public:
    CallMessage take_message() &&;
};

class OpeningCallMessageBuilderImpl {
public:
    CallMessage take_message() &&;
};

// CallMessage exposes move-out accessors for its fields; CallOutboundState chooses
// which fields to place together in each control-only fragment.

class RecordBatchSendQueueInterface {
public:
    // Construct one send queue per call, configured with that call's stream ID.
    explicit RecordBatchSendQueueInterface(std::uint64_t stream_id);
    virtual void enqueue_batch(RecordBatchWrapper&& batch, std::uint64_t total_bytes,
                               std::uint64_t consumed_budget, bool is_end_of_group) = 0;
    virtual std::uint32_t add_send_budget(std::uint32_t bytes) noexcept = 0;
    virtual std::optional<RecordBatchSlice> dequeue_slice(std::uint64_t max_record_batch_slice_bytes) = 0;
    virtual bool empty() const noexcept = 0;

protected:
    std::uint64_t stream_id_;
};

class CallOutboundState final : public CallOutboundStateInterface {
public:
    explicit CallOutboundState(std::uint64_t max_record_batch_slice_bytes)
        : CallOutboundStateInterface(max_record_batch_slice_bytes) {}
    void admit(OutboundMessage&& message) override;
    std::uint32_t add_peer_credit(std::uint32_t bytes) override;
    bool has_candidate() const noexcept override;
    bool has_pending_work() const noexcept override;
    std::optional<SelectedOutbound> next_message() override;

private:
    std::unique_ptr<RecordBatchSendQueueInterface> send_queue_;
    std::deque<CallMessage> pending_controls_;
    std::deque<CallMessage> terminal_controls_;
    // Outbound schema, readiness hint, and close state.
};
```

Selector tests provide a factory returning mock `CallOutboundStateInterface` objects to a real selector. They verify
that the factory receives the call ID and configured slice limit, stream-0 priority, the `CloseConnection` barrier,
round-robin order, duplicate-ready suppression, blocked candidates, retirement, and that `next_message()` is invoked
only on the selected mock. `CallOutboundState` tests use a stateful send-queue fake to check that the configured limit
reaches each slice request, credit blocking, pending-control priority over batch slices, schema-before-batch ordering,
close-after-queue-drain behavior, splitting mixed `CallMessage` values, and move-only ownership of each control
fragment and batch.

### Selector ownership structure
The selector owns stream-0 controls, active call states, and ready-call ordering. Each call state owns its controls and
record-batch send queue.

![Outbound selector ownership structure](diagrams/outbound_selector_structure.svg)

[Mermaid source](diagrams/outbound_selector_structure.mmd)

## Interfaces

### Selector implementation

`OutboundMessageSelector` stores `max_record_batch_slice_bytes` and passes the configured limit to the call-state
factory for every newly created state. The production factory creates `CallOutboundState`; selector tests inject mock
states configured with the same limit. Each call state uses its stored limit when requesting row-aligned slices. The
limit caps the sum of record-batch buffer bytes in a slice and is separate from the protocol's serialized FlatBuffer
frame-length limit, which excludes trailing inline buffers
([message layering](../../protocol/low_level/protocol.md#message-layering)). For an inbound call,
`EventLoop` registers the state after validating a new `OpenCall` and before applying credit from that message.
`retire_call(stream_id)` removes the ready entry and destroys the state on `CloseCall`; the selector stores only active
states. The factory closes over construction dependencies, so `EventLoop` neither creates nor receives a
`CallOutboundState` reference.

```cpp
class CallOutboundStateInterface;

using CallOutboundStateFactory =
    std::function<std::unique_ptr<CallOutboundStateInterface>(std::uint64_t stream_id,
                                                              std::uint64_t max_record_batch_slice_bytes)>;

class CallOutboundStateInterface {
public:
    explicit CallOutboundStateInterface(std::uint64_t max_record_batch_slice_bytes)
        : max_record_batch_slice_bytes_(max_record_batch_slice_bytes) {}
    virtual ~CallOutboundStateInterface() = default;
    virtual void admit(OutboundMessage&& message) = 0;
    virtual std::uint32_t add_peer_credit(std::uint32_t bytes) = 0;
    virtual bool has_candidate() const noexcept = 0;
    virtual bool has_pending_work() const noexcept = 0;
    // Returns only CallMessage or RecordBatchSlice alternatives defined by the write path contract.
    virtual std::optional<SelectedOutbound> next_message() = 0;

protected:
    const std::uint64_t max_record_batch_slice_bytes_;
};

class OutboundMessageSelector final : public OutboundMessageSelectorInterface {
public:
    OutboundMessageSelector(std::uint64_t max_record_batch_slice_bytes,
                            CallOutboundStateFactory make_call_state);
    void register_call(std::uint64_t stream_id) override;
    void admit(OutboundMessage&& message) override;
    std::uint32_t add_peer_credit(std::uint64_t stream_id, std::uint32_t bytes) override;
    std::optional<SelectedOutbound> next() override;
    void retire_call(std::uint64_t stream_id) override;

private:
    bool has_pending_call_work() const noexcept;
    std::uint64_t max_record_batch_slice_bytes_;
    CallOutboundStateFactory make_call_state_;
    std::unordered_map<std::uint64_t, std::unique_ptr<CallOutboundStateInterface>> calls_;
    std::deque<ControlMessage> stream_zero_controls_;
    SendReadyCallQueue ready_calls_;
};
```

## Behavior

### Admission sequences

The shared enqueue handoff to the selector is described in the
[write path design](event_loop_write_path_design.md#outboundmessageselectorinterface). These diagrams show the
selector's admission details.

**Admit an opening call** ([Mermaid source](diagrams/event_loop_outbound_open_call_sequence.mmd)) registers the call state before
admitting its opening builder.

![Admit an opening call](diagrams/event_loop_outbound_open_call_sequence.svg)

**Admit a later call message** ([Mermaid source](diagrams/event_loop_outbound_call_message_sequence.mmd)) routes it to a
registered call state and discards it if that state was retired.

![Admit a later call message](diagrams/event_loop_outbound_call_message_sequence.svg)

### Choosing the next call

`SendReadyCallQueue` is a FIFO of IDs with at most one entry per call. Selector admission and credit delegation mark
an affected call ready. `next()` first selects the front stream-0 control, if one is eligible. Otherwise it pops call
IDs until a state reports `has_candidate()`, invokes that state's `next_message()`, and returns its `SelectedOutbound`
variant. The call state uses its stored `max_record_batch_slice_bytes` when requesting a batch slice. A call state
returns only the `CallMessage` or `RecordBatchSlice` alternatives; the selector returns `ControlMessage` for stream-0
selections. It does not inspect call-control fragments or call `RecordBatchSendQueueInterface`. After a selected call
message it requeues the call at the tail if its state still has a candidate. A state that returns no message because it
is blocked is not requeued until new work or credit arrives. Each call receives one frame opportunity per visit, and a
selection attempt examines no more call IDs than were ready when it began.

**Select the next outbound message** ([Mermaid source](diagrams/event_loop_outbound_next_sequence.mmd)) shows stream-0 priority,
ready-call selection, call-state selection, and row-aligned batch slicing.

![Select the next outbound message](diagrams/event_loop_outbound_next_sequence.svg)

A call-7 batch B blocked on credit does not prevent that call's later independent `Reset` R from being selected by
`CallOutboundState`; after credit arrives, B's next slice becomes selectable. If calls 7 and 9 remain ready, the
selector alternates their IDs while stream 0 is empty.

#### CloseConnection barrier

The stream-0 FIFO has priority over ready calls, except that its front `CloseConnection` waits for all previously
accepted call work. The selector checks `has_pending_work()` on its call states for that barrier and continues to serve
ready calls while it waits. Sustained ordinary stream-0 traffic can delay calls.

## Cross-cutting concepts and decisions

### Selector responsibilities and ownership

The production `OutboundMessageSelector` implements `OutboundMessageSelectorInterface`. For a nonzero stream, the
selector chooses a ready call ID and that call's state chooses its message. `next()` returns a `SelectedOutbound`
variant. Each alternative carries its stream ID, including the per-call queue's ID on `RecordBatchSlice`.

The selector owns the stream-0 control FIFO and one `CallOutboundStateInterface` object for each active nonzero call.
It stores accepted stream-0 messages in the control FIFO and routes call messages by their bound stream ID to the active
call state. `OutboundMessageSelector::admit()` then marks the call ready when appropriate. An accepted local opening
builder registers its call state before the selector admits that builder. A message for a call ID whose state was
already retired is debug-logged and discarded; admission does not recreate the state. Admission and
`RecordBatchSendQueueInterface::enqueue_batch()` are infallible for Context-accepted messages.

The selector delegates verified peer credit to the appropriate state's `add_peer_credit()`. The state passes the
grant to `RecordBatchSendQueueInterface::add_send_budget()` and returns the debt-reconciled allowance through the
selector to its caller. The corresponding inbound processing publishes it to Context. The selector ignores credit for a
retired call. `available_budget()` is an admission-accounting value, not a send-readiness test. The
[data-stream rules](../../protocol/low_level/data_stream.md#send-budget-and-resetrow_id) govern credit and the first
batch; [stream management](../stream_management.md) governs call identity.

## Quality and risks

### Selector verification
Tests exercise a real selector with mock call states and a stateful send-queue fake for per-call transitions. Coverage
includes retirement, blocked batches, fairness, stream-0 priority, and the `CloseConnection` barrier.
