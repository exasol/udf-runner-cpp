# EventLoop Outbound Selector Design

## Context and goals

### Selector boundary
This component specifies the concrete outbound selector and its per-call state; the
`OutboundMessageSelectorInterface` , `SelectedOutbound` , and `RecordBatchSlice` contracts are
authoritative in the
[EventLoop write path](event_loop_write_path_design.md#selector-interface-contract) .

### Shared EventLoop policy
Shared EventLoop state and readiness orchestration are authoritative in the
[design overview](event_loop_design_overview.md#component-decision-ownership) .

## Constraints and strategy

### Wire and slice limits
The protocol defines message order and send-budget rules; the selector chooses among admitted
messages and uses `max_record_batch_slice_bytes` independently of the serialized frame limit, which
excludes trailing inline buffers under
[message layering](../../protocol/low_level/protocol.md#message-layering) .

### Stream and call authority
[Stream management](../stream_management.md) defines call identity, and
[data-stream rules](../../protocol/low_level/data_stream.md#send-budget-and-resetrow_id) define peer
credit and first-batch behavior.

## Structure

### Selector component map
The production selector owns stream-0 controls, active call states, and a queue of ready call IDs;
each call state owns call controls and one record-batch send queue.

| Component | Responsibility | Owns |
| --- | --- | --- |
| [`OutboundMessageSelector`](#class-outboundmessageselector) | Admits outbound messages, delegates credit, manages call-state lifetime, and selects messages | Stream-0 FIFO, active call-state map, and `SendReadyCallQueue` |
| [`CallOutboundStateFactory`](#class-calloutboundstatefactory) | Creates each call's state with its stream ID and configured slice limit | Captured call-state construction dependencies |
| [`CallOutboundStateInterface`](#class-calloutboundstateinterface) | Defines per-call admission, credit, readiness, and next-message operations | Configured slice limit |
| [`CallOutboundState`](#class-calloutboundstate) | Chooses one call's next control message or record-batch slice | Schema, controls, close state, and send queue |
| [`SendReadyCallQueue`](#class-sendreadycallqueue) | Queues ready IDs without duplicate entries | FIFO of ready call IDs |
| [`RecordBatchSendQueueInterface`](#class-recordbatchsendqueueinterface) | Owns pending batches, credit accounting, and row-aligned slicing for one call | Batch queue and slicing/accounting state |

### Outbound selector ownership diagram
The diagram shows selector-owned structures and the send-queue boundary for each active call.

![Outbound selector ownership structure](diagrams/outbound_selector_structure.svg)

[Mermaid source](diagrams/outbound_selector_structure.mmd)

### Class: OutboundMessageSelector

#### Context and goals

##### Connection-wide selection
`OutboundMessageSelector` admits connection and call messages, delegates peer credit, tracks active
calls, and selects the next outbound message for the sender.

#### Constraints and strategy

##### Active-call slice configuration
The selector passes `max_record_batch_slice_bytes` to each newly created call state and stores only
active states; EventLoop registers a peer opening after validation and before applying credit.

#### Structure

##### Selector state
The selector owns the stream-0 control FIFO, active call-state map, ready-call queue, and call-state
factory.

```mermaid
classDiagram
    class OutboundMessageSelector
    class OutboundMessageSelectorInterface
    class CallOutboundStateInterface
    class SendReadyCallQueue
    class ControlMessage
    OutboundMessageSelector ..|> OutboundMessageSelectorInterface
    OutboundMessageSelector *-- CallOutboundStateInterface
    OutboundMessageSelector *-- SendReadyCallQueue
    OutboundMessageSelector o-- ControlMessage : stream-0 FIFO
```

#### Interfaces

##### Concrete selector contract
The selector implements the sender-facing interface defined in the
[write path design](event_loop_write_path_design.md#selector-interface-contract) ; its factory hides
call-state construction from EventLoop.

```cpp
class OutboundMessageSelector final : public OutboundMessageSelectorInterface {
public:
    OutboundMessageSelector(std::uint64_t max_record_batch_slice_bytes,
                            CallOutboundStateFactory make_call_state);
    void register_call(std::uint64_t stream_id) override;
    void admit(OutboundMessage&& message) override;
    void begin_peer_close() noexcept override;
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
    bool peer_close_received_{};
};
```

#### Behavior

##### Opening-call admission
A local opening builder registers its call state before admission, and a peer opening registers
after validation but before the message's peer credit is applied.

![Admit an opening call](diagrams/event_loop_outbound_open_call_sequence.svg)

[Mermaid source](diagrams/event_loop_outbound_open_call_sequence.mmd)

##### Later call-message admission
The selector routes a call message to its registered state and debug-logs and discards a message for
a retired ID without recreating that state.

![Admit a later call message](diagrams/event_loop_outbound_call_message_sequence.svg)

[Mermaid source](diagrams/event_loop_outbound_call_message_sequence.mmd)

##### Select the next outbound message
The selector chooses an eligible stream-0 control first, otherwise visits ready call IDs, asks the
selected state for one message, and requeues a state with another candidate at the tail.

![Select the next outbound message](diagrams/event_loop_outbound_next_sequence.svg)

[Mermaid source](diagrams/event_loop_outbound_next_sequence.mmd)

##### CloseConnection barrier and peer-close response
An initiating stream-0 `CloseConnection` waits until previously accepted call states have no pending
work. After receiving a peer `CloseConnection`, the selector drops ordinary outbound messages,
ignores the drain barrier for the reply, and selects the stream-0 `CloseConnection` reply as soon as
any already-started frame completes. No new ordinary frame starts after peer close. In a simultaneous
close, the received message completes the exchange and no second reply is admitted.

#### Cross-cutting concepts and decisions

##### Peer credit delegation
The selector delegates credit to the matching active call state and ignores credit for a retired ID;
[CallOutboundState grant reconciliation](#peer-grant-reconciliation) defines debt handling.

##### Readiness and work accounting
`available_budget()` accounts for admission and is not a send-readiness test; a state that reports
no candidate because it is blocked is not requeued until new work or credit arrives.

#### Quality and risks

##### Fair selection bound
Each ready call receives one frame opportunity per visit, duplicate ready entries are suppressed,
and a selection attempt examines no more IDs than were ready when it began.

##### Selector verification
Tests use a real selector with mock call states to cover factory configuration, stream-0 priority,
close barriers, peer-close suppression and reply priority despite credit-blocked batches, round-robin
order, duplicate suppression, blocked candidates, retirement, and selected-state calls. EventLoop
dispatch scenarios also cover completing a partially written ordinary frame before the close reply.

### Class: CallOutboundStateInterface

#### Context and goals

##### Per-call contract
The interface defines admission, peer-credit accounting, candidate queries, pending-work queries,
and one-message selection for a single call.

#### Constraints and strategy

##### Slice-size contract
Each state receives the configured maximum record-batch slice size and uses it for every slice
request.

#### Structure

##### State and selector relationship
The selector owns one interface instance per active nonzero stream and does not inspect its internal
call or send-queue fields.

```mermaid
classDiagram
    class OutboundMessageSelector
    class CallOutboundStateInterface
    OutboundMessageSelector *-- CallOutboundStateInterface
```

#### Interfaces

##### Per-call interface
`next_message()` returns only a `CallMessage` or `RecordBatchSlice` alternative; the selector
supplies stream-0 `ControlMessage` values.

```cpp
class CallOutboundStateInterface {
public:
    explicit CallOutboundStateInterface(std::uint64_t max_record_batch_slice_bytes)
        : max_record_batch_slice_bytes_(max_record_batch_slice_bytes) {}
    virtual ~CallOutboundStateInterface() = default;
    virtual void admit(OutboundMessage&& message) = 0;
    virtual std::uint32_t add_peer_credit(std::uint32_t bytes) = 0;
    virtual bool has_candidate() const noexcept = 0;
    virtual bool has_pending_work() const noexcept = 0;
    virtual std::optional<SelectedOutbound> next_message() = 0;

protected:
    const std::uint64_t max_record_batch_slice_bytes_;
};
```

#### Behavior

##### Candidate selection
The selector calls `next_message()` only after the state reports a selectable candidate and requeues
the state only when another candidate remains.

#### Cross-cutting concepts and decisions

##### State retirement
`retire_call()` removes the ready ID and destroys the call-state object on `CloseCall` .

#### Quality and risks

##### Mock boundary
Selector tests exercise this interface through a real selector, verifying interactions at the
call-state boundary.

### Class: CallOutboundState

#### Context and goals

##### Per-call message choice
`CallOutboundState` owns one call's outbound schema, pending controls, terminal controls, send
queue, and local close state, and it makes every per-call control-versus-batch choice.

#### Constraints and strategy

##### Accepted builder ownership
Concrete opening and ordinary call builders expose an internal `take_message() &&` operation;
worker-facing builder interfaces do not change.

#### Structure

##### Control and batch storage
The state stores pending and terminal call-control fragments separately and delegates pending
batches, peer credit, and all slice progress to one `RecordBatchSendQueueInterface` configured with
the call's stream ID.

```mermaid
classDiagram
    class CallOutboundState
    class RecordBatchSendQueueInterface
    class CallMessage
    class RecordBatchWrapper
    CallOutboundState *-- RecordBatchSendQueueInterface
    CallOutboundState o-- CallMessage : control queues
    RecordBatchSendQueueInterface o-- RecordBatchWrapper
```

#### Interfaces

##### Admission ownership transfer
Admission divides accepted `CallMessage` fields into pending controls (`OpenCall`, `DataSchema` ,
`Payloads` , `Reset` , next-send budget, and nonterminal `Error` ), terminal controls (`CloseCall`
and terminal `Error` ), state updates, and an optional record batch; nonempty fragments and the
batch move into scheduler-owned state.

```cpp
void CallOutboundState::admit(OutboundMessage&& outbound) {
    auto builder = take_call_builder(std::move(outbound));
    CallMessage message = std::move(*builder).take_message();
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
```

##### State contract
The concrete class implements the per-call interface and retains the configured slice limit in its
base interface.

```cpp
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

#### Behavior

##### Per-call selection order
The state selects FIFO pending controls before requesting the next row-aligned batch slice and
selects terminal controls only after pending controls and the send queue are empty.

##### Peer grant reconciliation
The state passes each grant to `RecordBatchSendQueueInterface::add_send_budget()` and returns the
debt-reconciled allowance through the selector to inbound dispatch.

##### Independent controls while credit-blocked
A call-7 batch B blocked on credit does not prevent an independent `Reset` R from being selected;
when credit arrives, B's next slice becomes selectable.

#### Cross-cutting concepts and decisions

##### Batch sizing and ownership
The send queue computes row sizes when selecting slices, and `ArrowArrayWrapper` and
`RecordBatchWrapper` retain their releasers through queueing, encoding, and partial writes.

#### Quality and risks

##### Composite builder splitting
One accepted builder may produce multiple frames; each fragment retains the original stream ID,
contains no record batch, empty fragments are omitted, and the send queue preserves logical batch
order.

##### Call-state verification
Tests use a stateful send-queue fake for slice limits, credit blocking, control priority,
schema-before-batch order, close-after-drain behavior, mixed message splitting, and move-only
ownership.

### Class: CallOutboundStateFactory

#### Context and goals

##### Call-state construction
The factory creates one `CallOutboundStateInterface` for a stream ID and configured slice limit.

#### Constraints and strategy

##### Dependency capture
The factory closes over call-state construction dependencies so EventLoop neither creates nor
receives a concrete call-state reference.

#### Structure

##### Factory ownership
`OutboundMessageSelector` stores the factory and invokes it only when registering a new active call.

```mermaid
classDiagram
    class OutboundMessageSelector
    class CallOutboundStateFactory
    class CallOutboundStateInterface
    OutboundMessageSelector o-- CallOutboundStateFactory
    CallOutboundStateFactory ..> CallOutboundStateInterface : creates
```

#### Interfaces

##### Factory type
The type supplies both the stream ID and slice limit to each newly created state.

```cpp
using CallOutboundStateFactory =
    std::function<std::unique_ptr<CallOutboundStateInterface>(std::uint64_t stream_id,
                                                              std::uint64_t max_record_batch_slice_bytes)>;
```

#### Behavior

##### Factory invocation
`register_call()` creates the state with the configured slice limit and stores it under the stream
ID.

#### Cross-cutting concepts and decisions

##### Test substitution
Selector tests inject mock state implementations through this factory while exercising the real
selector.

#### Quality and risks

##### Active state ownership
The selector stores only registered states and destroys a state when its call is retired.

### Class: SendReadyCallQueue

#### Context and goals

##### Ready-call ordering
`SendReadyCallQueue` holds FIFO call IDs that may have selectable work and prevents duplicate
entries.

#### Constraints and strategy

##### One ready entry per call
Admission and credit updates mark affected calls ready, while blocked calls remain absent until new
work or credit arrives.

#### Structure

##### Ready ID storage
The queue owns only call IDs and leaves each call's message state to `CallOutboundState` .

```mermaid
classDiagram
    class SendReadyCallQueue
    class StreamId
    SendReadyCallQueue o-- StreamId
```

#### Interfaces

##### Ready queue operations
The selector uses readiness insertion, removal, and FIFO pop operations to maintain round-robin
visitation.

#### Behavior

##### Tail requeue
After one call message is selected, the selector requeues the ID at the tail only if its state still
has a candidate.

#### Cross-cutting concepts and decisions

##### Selection fairness
Each visit yields at most one frame opportunity for a call, preventing a continuously ready call
from monopolizing selection.

#### Quality and risks

##### Bounded selection scan
A selection attempt examines no more call IDs than were ready when it began.

### Class: RecordBatchSendQueueInterface

#### Context and goals

##### Per-call batch storage
The send queue owns pending batches, peer send-budget accounting, first-batch exemption, and
row-aligned slicing progress for one call.

#### Constraints and strategy

##### Slice byte limit
A slice caps the sum of record-batch buffer bytes and is separate from the protocol's serialized
FlatBuffer frame-length limit.

#### Structure

##### Queue call identity
Each queue is configured with one stream ID and includes that ID in every `RecordBatchSlice` ;
byte-accounting fields remain internal.

```mermaid
classDiagram
    class CallOutboundState
    class RecordBatchSendQueueInterface
    class RecordBatchSlice
    CallOutboundState *-- RecordBatchSendQueueInterface
    RecordBatchSendQueueInterface ..> RecordBatchSlice : dequeues
```

#### Interfaces

##### Batch queue contract
Admission receives an owned batch with total byte and consumed-budget metadata; slicing receives the
maximum slice size.

```cpp
class RecordBatchSendQueueInterface {
public:
    explicit RecordBatchSendQueueInterface(std::uint64_t stream_id);
    virtual void enqueue_batch(RecordBatchWrapper&& batch, std::uint64_t total_bytes,
                               std::uint64_t consumed_budget, bool is_end_of_group) = 0;
    virtual std::uint32_t add_send_budget(std::uint32_t bytes) noexcept = 0;
    virtual std::optional<RecordBatchSlice> dequeue_slice(
        std::uint64_t max_record_batch_slice_bytes) = 0;
    virtual bool empty() const noexcept = 0;
};
```

#### Behavior

##### Row-aligned selection
The send queue computes row sizes while selecting slices and preserves logical batch order across
successive slice requests.

#### Cross-cutting concepts and decisions

##### Wrapper lifetime
Batch wrappers preserve their buffer releaser throughout queueing, encoding, and partial
transmission.

#### Quality and risks

##### Admission accounting
`add_send_budget()` reconciles peer grants with batch debt and returns the allowance passed back
through the selector to inbound dispatch.

## Interfaces

### Sender-facing selector interface
The
[OutboundMessageSelectorInterface contract](event_loop_write_path_design.md#selector-interface-contract)
defines the selector operations and selected-message alternatives consumed by
`OutboundMessageSender` .

## Behavior

### Selector scenarios
The [opening-call admission](#opening-call-admission) ,
[later-message admission](#later-call-message-admission) ,
[next-message selection](#select-the-next-outbound-message) , and
[close barrier](#closeconnection-barrier) concerns define selector runtime behavior.

## Cross-cutting concepts and decisions

### Credit and identity authority
The protocol owns wire-level credit rules and stream management owns call identity; selector
behavior is limited to active local scheduling state.

## Quality and risks

### Selector boundary tests
The [selector tests](#selector-verification) and [call-state tests](#call-state-verification) cover
real selection behavior through mock call states and stateful send-queue fakes.
