# EventLoop Write Path Design

This document describes outbound message admission, selection, encoding, and transmission. Shared EventLoop state and
readiness orchestration are described in the [design overview](event_loop_design_overview.md). The low-level protocol
and data-stream rules linked there remain authoritative for wire behavior.

## Write path components

| Component | Responsibility | Owns |
| --- | --- | --- |
| `OutboundMessageSender` | Admits outbound work and writes selected messages until the socket blocks | Selector interface, encoder, active-transmission factory, and optional active transmission |
| `OutboundMessageSelector` | Prioritizes stream-0 controls and chooses the next message from a ready call | Stream-0 control FIFO, ready-call queue, and active call states |
| `CallOutboundState` | Chooses a call's next control message or record-batch slice | Outbound schema, configured slice limit, pending controls, close state, and one `RecordBatchSendQueueInterface` |
| `WireMessageEncoder` | Encodes one selected message into an `EncodedTransmission`; throws on failure | Temporary conversion state |
| `ActiveTransmissionFactoryInterface` | Creates an active transmission from encoded buffers | No state |
| `SocketActiveTransmissionFactory` | Implements the factory interface and creates socket-bound transmissions | Borrowed socket reference |
| `ActiveTransmissionInterface` (implemented by `ActiveTransmission`) | Reports completion or would-block and throws other socket failures | Encoded buffers, borrowed socket reference, segment index, and byte offset |

## EventLoop outbound dispatch

The overview calls these private helpers after inbound processing. Outbound queue admission precedes transmission:

`admit_outbound_messages()` drains the eventfd when reported ready, then admits all queued messages until the queue is
empty or a terminal error is stored:

```cpp
void EventLoop::admit_outbound_messages(bool notification_ready) {
    if (notification_ready) drain_outbound_notification_until_would_block();
    OutboundMessage message;
    while (!has_terminal_error() && outbound_queue_.try_dequeue(message)) {
        outbound_sender_.admit(std::move(message));
    }
}
```

`EventLoop` asks `OutboundMessageSender` to write after queue admission. The sender tries a newly selected message
immediately, even without socket-writable readiness; it resumes an existing transmission only when the socket was
reported writable. It completes one frame before selecting another, and runs until the socket would block or no
message is selectable. The sender has no separate per-dispatch byte budget:

```cpp
void EventLoop::write_outbound_until_would_block(bool socket_writable) {
    if (has_terminal_error()) return;
    try {
        outbound_sender_.write_until_would_block(socket_writable);
    } catch (const std::system_error& error) {
        store_first_error({"IO_ERROR", error.what()});
    } catch (const std::exception& error) {
        store_first_error({"INTERNAL_ERROR", error.what()});
    } catch (...) {
        store_first_error({"INTERNAL_ERROR", "unknown outbound failure"});
    }
}
```

## OutboundMessageSender

`OutboundMessageSender` is the only EventLoop-facing owner of outbound selection and transmission state. EventLoop
forwards admitted messages, call registration and retirement, and verified peer credit to it. Its write operation
contains the selection, encoding, and transmission loop; `has_pending_write()` supplies the readiness snapshot
without exposing the selector or active-transmission interfaces. It is true only while a selected transmission still
has bytes to write; queued but unselected work does not require writable interest because a newly selected
transmission is tried immediately.
The constructor takes ownership of an `OutboundMessageSelectorInterface` and an
`ActiveTransmissionFactoryInterface`; it does not own or access the socket. EventLoop remains the socket owner and
constructs `SocketActiveTransmissionFactory` with a borrowed `Socket&`. The factory and every transmission it creates
remain within the socket's lifetime. The concrete selector is
constructed with `max_record_batch_slice_bytes` and the
call-state factory; it passes that limit to each call-state constructor. Each call state uses its stored limit when
requesting row-aligned slices. The limit caps the sum of record-batch buffer bytes in a slice and is separate from
the protocol's serialized FlatBuffer frame-length limit, which excludes trailing inline buffers
([message layering](../protocol/low_level/protocol.md#message-layering)):

The sender requires non-null selector and factory dependencies. If the factory returns a null transmission, the sender
throws an internal error that follows the EventLoop terminal-error path.

![EventLoop sending components](event_loop_sending_components.svg)

[Mermaid source](event_loop_sending_components.mmd)

```cpp
enum class WriteStatus { Complete, WouldBlock };

struct EncodedTransmission {
    // Owns the length prefix, serialized frame, inline-buffer segments, and their buffer owners.
};

class ActiveTransmissionInterface {
public:
    virtual ~ActiveTransmissionInterface() = default;
    virtual WriteStatus continue_write() = 0;
};

class ActiveTransmissionFactoryInterface {
public:
    virtual ~ActiveTransmissionFactoryInterface() = default;
    virtual std::unique_ptr<ActiveTransmissionInterface> create(EncodedTransmission&& encoded) = 0;
};

class SocketActiveTransmissionFactory final : public ActiveTransmissionFactoryInterface {
public:
    explicit SocketActiveTransmissionFactory(socket::Socket& socket) : socket_(socket) {}
    std::unique_ptr<ActiveTransmissionInterface> create(EncodedTransmission&& encoded) override;

private:
    socket::Socket& socket_; // Borrowed; EventLoop outlives the factory and its transmissions.
};

class OutboundMessageSelectorInterface;

class CallOutboundStateInterface;
using CallOutboundStateFactory =
    std::function<std::unique_ptr<CallOutboundStateInterface>(std::uint64_t stream_id,
                                                              std::uint64_t max_record_batch_slice_bytes)>;

class OutboundMessageSender final {
public:
    OutboundMessageSender(std::unique_ptr<OutboundMessageSelectorInterface> selector,
                          WireMessageEncoder encoder,
                          std::unique_ptr<ActiveTransmissionFactoryInterface> make_transmission)
        : selector_(std::move(selector)), encoder_(std::move(encoder)),
          make_transmission_(std::move(make_transmission)) {}
    ~OutboundMessageSender(); // Defined after OutboundMessageSelectorInterface is complete.

    void admit(OutboundMessage&& message);
    void register_call(std::uint64_t stream_id);
    std::uint32_t add_peer_credit(std::uint64_t stream_id, std::uint32_t bytes);
    void retire_call(std::uint64_t stream_id);
    [[nodiscard]] bool has_pending_write() const noexcept;
    void write_until_would_block(bool socket_writable);

private:
    std::unique_ptr<OutboundMessageSelectorInterface> selector_;
    WireMessageEncoder encoder_;
    std::unique_ptr<ActiveTransmissionFactoryInterface> make_transmission_;
    std::unique_ptr<ActiveTransmissionInterface> active_transmission_;
};

void OutboundMessageSender::write_until_would_block(bool socket_writable) {
    bool may_write = socket_writable;
    while (true) {
        if (!active_transmission_) {
            auto selected = selector_->next();
            if (!selected) return;
            auto encoded = encoder_.encode(std::move(*selected));
            active_transmission_ = make_transmission_->create(std::move(encoded));
            if (!active_transmission_) throw std::logic_error("active-transmission factory returned null");
            may_write = true; // Try the first nonblocking write immediately.
        }
        if (!may_write) return;

        if (active_transmission_->continue_write() == WriteStatus::WouldBlock) return;
        active_transmission_.reset(); // Complete before selecting the next message.
        may_write = true;
    }
}
```

Encoding failures and non-would-block socket failures throw. `ActiveTransmissionInterface::continue_write()` reports
`WouldBlock` for `EAGAIN` or `EWOULDBLOCK` while retaining its progress; `EINTR` is retried by the socket operation.
EventLoop converts propagated exceptions to `ErrorInfo` at this outbound boundary and stores the first terminal error.

## OutboundMessageSelector

`OutboundMessageSender` owns an `OutboundMessageSelectorInterface`; the production `OutboundMessageSelector`
implements that interface. For a nonzero stream, the selector chooses a ready call ID and that call's state chooses its
message. The selector returns a `SelectedOutbound` variant to the sender. `WireMessageEncoder` turns it into an
`EncodedTransmission`, and the injected factory creates an `ActiveTransmissionInterface` whose production implementation
borrows the factory's socket and owns the encoded buffers while writing. The sender finishes that transmission before
selecting again. Each alternative carries its stream ID, including the per-call queue's ID on `RecordBatchSlice`.

The selector owns the stream-0 control FIFO and one `CallOutboundStateInterface` object for each active nonzero call.
The sender hides `OutboundMessageSelector`, `CallOutboundStateInterface`, and `SelectedOutbound` from EventLoop.

The selector stores accepted stream-0 messages in its control FIFO and routes call messages by their bound stream ID
to the active call state. `OutboundMessageSelector::admit()` then marks the call ready when appropriate. An accepted
local opening builder registers its call state before the selector admits that builder. A message for a call ID whose
state was already retired is debug-logged and discarded; admission does not recreate the state. Admission and
`RecordBatchSendQueueInterface::enqueue_batch()` are infallible for Context-accepted messages.

The selector delegates verified peer credit to the appropriate state's `add_peer_credit()`. The state passes the
grant to `RecordBatchSendQueueInterface::add_send_budget()` and returns the debt-reconciled allowance through the
selector and sender to EventLoop, which publishes it to Context with the corresponding inbound message. The selector
ignores credit for a retired call. `available_budget()` is an admission-accounting value, not a send-readiness test. The
[data-stream rules](../protocol/low_level/data_stream.md#send-budget-and-resetrow_id) govern credit and the first
batch; [stream management](stream_management.md) governs call identity.

### Selector interface

```cpp
class ControlMessageBuilderImpl {
public:
    ControlMessage take_message() &&;
};

struct RecordBatchSlice {
    std::uint64_t stream_id;
    RecordBatchWrapper record_batch;
    bool is_end_of_group;
};

using SelectedOutbound = std::variant<ControlMessage, CallMessage, RecordBatchSlice>;

class CallOutboundStateInterface {
public:
    explicit CallOutboundStateInterface(std::uint64_t max_record_batch_slice_bytes)
        : max_record_batch_slice_bytes_(max_record_batch_slice_bytes) {}
    virtual ~CallOutboundStateInterface() = default;
    virtual void admit(OutboundMessage&& message) = 0;
    virtual std::uint32_t add_peer_credit(std::uint32_t bytes) = 0;
    virtual bool has_candidate() const noexcept = 0;
    virtual bool has_pending_work() const noexcept = 0;
    // Returns only CallMessage or RecordBatchSlice alternatives.
    virtual std::optional<SelectedOutbound> next_message() = 0;

protected:
    const std::uint64_t max_record_batch_slice_bytes_;
};

class OutboundMessageSelectorInterface {
public:
    virtual ~OutboundMessageSelectorInterface() = default;
    virtual void register_call(std::uint64_t stream_id) = 0;
    virtual void admit(OutboundMessage&& message) = 0;
    virtual std::uint32_t add_peer_credit(std::uint64_t stream_id, std::uint32_t bytes) = 0;
    virtual std::optional<SelectedOutbound> next() = 0;
    virtual void retire_call(std::uint64_t stream_id) = 0;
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

### Choosing the next call

The selector stores `max_record_batch_slice_bytes` so it can pass the configured limit to the call-state factory for
each newly created state. The factory creates each `CallOutboundStateInterface`; the production factory creates
`CallOutboundState`, while selector tests inject mock states configured with the same limit. An accepted local opening
builder registers its state during selector admission. For an inbound call, `EventLoop` registers the state after
validating a new `OpenCall` and before applying credit from that message. `retire_call(stream_id)` removes the ready
entry and destroys the state on `CloseCall`; the selector stores only active states. The factory closes over construction
dependencies, so `EventLoop` neither creates nor receives a `CallOutboundState` reference.

`SendReadyCallQueue` is a FIFO of IDs with at most one entry per call. Selector admission and credit delegation mark
an affected call ready. `next()` first selects the front stream-0 control, if one is eligible. Otherwise it pops call IDs
until a state reports `has_candidate()`, invokes that state's `next_message()`, and returns its `SelectedOutbound`
variant. The call state uses its stored `max_record_batch_slice_bytes` when requesting a batch slice. A call state
returns only the `CallMessage` or `RecordBatchSlice` alternatives; the selector returns `ControlMessage` for stream-0
selections. It
does not inspect call-control fragments or call `RecordBatchSendQueueInterface`. After a selected call message it
requeues the call at the tail if its state still has a candidate. A state that returns no message because it is
blocked is not requeued until new work or credit arrives. Each call receives one frame opportunity per visit, and a
selection attempt examines no more call IDs than were ready when it began.

The stream-0 FIFO has priority over ready calls, except that its front `CloseConnection` waits for all previously
accepted call work. The selector checks `has_pending_work()` on its call states for that barrier and continues to
serve ready calls while it waits. The sender requests another selection only after the active transmission is
complete. Sustained ordinary stream-0 traffic can delay calls.

A call-7 batch B blocked on credit does not prevent that call's later independent `Reset` R from being selected by
`CallOutboundState`; after credit arrives, B's next slice becomes selectable. If calls 7 and 9 remain ready, the
selector alternates their IDs while stream 0 is empty. `ActiveTransmission` finishes each selected frame before the
sender asks the selector for another message.

The sender does not request another selection while an active transmission exists. It first completes that frame,
then calls `OutboundMessageSelector::next()`. Therefore, when `send_queue.empty()` becomes true after selecting the
last slice, the selector cannot select the following `CloseCall` until that slice's active transmission has
completed. The selector does not need to observe or track active transmission state.

The outbound sequences separate the handoff to `OutboundMessageSelector`, selector admission details, message
selection, and sender-level transmission:

**Enqueue an outbound builder** ([Mermaid source](event_loop_outbound_enqueue_sequence.mmd)) shows the shared handoff
from `Context` through the outbound queue, `EventLoop`, and `OutboundMessageSender` to `OutboundMessageSelector`.

![Enqueue an outbound builder](event_loop_outbound_enqueue_sequence.svg)

**Admit an opening call** ([Mermaid source](event_loop_outbound_open_call_sequence.mmd)) shows the selector registering
the call state before admitting the opening builder.

![Admit an opening call](event_loop_outbound_open_call_sequence.svg)

**Admit a later call message** ([Mermaid source](event_loop_outbound_call_message_sequence.mmd)) shows the selector
routing it to a registered call state and discarding it if the state was retired.

![Admit a later call message](event_loop_outbound_call_message_sequence.svg)

**Select the next outbound message** ([Mermaid source](event_loop_outbound_next_sequence.mmd)) shows only selector
details: stream-0 priority, ready-call selection, call-state selection, and row-aligned batch slicing.

![Select the next outbound message](event_loop_outbound_next_sequence.svg)

**Write and transmit an outbound message** ([Mermaid source](event_loop_outbound_sender_sequence.mmd)) shows the
EventLoop-facing handoff among `OutboundMessageSender`, `OutboundMessageSelector`, `WireMessageEncoder`,
`ActiveTransmissionFactoryInterface`, and `ActiveTransmissionInterface`. The socket remains implicit because the
factory binds it to the active transmission.

![Write and transmit an outbound message](event_loop_outbound_sender_sequence.svg)

Selector tests provide a factory returning mock `CallOutboundStateInterface` objects to a real selector. They verify
that the factory receives the call ID and configured slice limit, stream-0 priority, the `CloseConnection` barrier,
round-robin order, duplicate-ready suppression, blocked candidates, retirement, and that `next_message()` is invoked
only on the selected mock. Sender tests inject a mock selector and an active-transmission factory; they verify that a
would-block transmission is retained and resumed, another selection happens only after completion, and a null factory
result becomes a terminal internal failure.

## CallOutboundState

`CallOutboundState` is a separate scheduler-side class implementing `CallOutboundStateInterface`. It owns one call's
outbound schema, a FIFO of pending call-control fragments, one `RecordBatchSendQueueInterface`, and local close
state. The send queue owns the pending batches and all slicing progress. The selector does not inspect these fields
or make per-call control-versus-batch choices.

The concrete opening and ordinary call builder implementations provide the internal `take_message() &&` operation;
worker-facing builder interfaces do not change. The send queue owns peer credit, batch debt, the first-batch credit
exemption, all batch slicing progress, and row-aligned slicing; it computes row sizes when selecting a slice, as
assumed from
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
original stream ID, and empty fragments are omitted.

`CallOutboundState::next_message()` makes every per-call message choice. It preserves FIFO order within each control
queue and relies on `RecordBatchSendQueueInterface` to preserve logical batch order. It selects `pending_controls`
before requesting a batch slice with its stored `max_record_batch_slice_bytes`, then selects `terminal_controls` only
when `send_queue.empty()` is true. One accepted composite builder may therefore produce multiple frames and
peer-visible views without the call state tracking slice boundaries. These choices respect the
[wire close rules](../protocol/low_level/protocol.md#close-semantics).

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

CallOutboundState tests use a stateful send-queue fake to check that the constructor-configured limit reaches each
slice request, credit blocking, pending-control priority over batch slices, standalone schema-before-batch ordering,
close-after-queue-drain behavior, splitting mixed `CallMessage` values, and move-only ownership of each control
fragment and batch.

## Close, failure, and ownership

A selected frame transfers from `WireMessageEncoder` to `EncodedTransmission`, then moves into the
`ActiveTransmissionInterface` returned by the factory. The active transmission keeps its buffers until its write
completes or the loop aborts.

`CloseConnection` is the last accepted connection message. The selector makes it eligible only after its call states
report no pending work. Because the sender asks for another selection only after the active transmission completes,
the close cannot pass an active frame. While it waits, the selector continues to serve ready calls despite stream-0
priority. Once the close frame completes, the loop sends no ordinary traffic and waits for the peer's close message to
complete the exchange.

Conversion, slicing, encoding, factory, and non-would-block socket failures throw to the EventLoop outbound boundary,
which stores the first terminal error. The loop stops ordinary socket work and releases unselected controls, batches,
and active owners. A selected message is not retried after an encoder or factory failure because the connection is
terminal. The sender treats a null active-transmission factory result as an internal failure. Successful factory
creation transfers buffer ownership from `EncodedTransmission` to the active transmission.

An active transmission owns its encoded buffers until completion or abort, and another message is selected only after
that transmission completes.
