# Send Budget Reconciliation

## Purpose and queue boundaries

This design describes how context-side batch admission and background-side peer credit accounting fit together. Two distinct queues are involved:

1. The **cross-thread outbound queue** carries each record batch, its serialized buffer size, and the context budget charged for it from the worker/context thread to the background I/O thread. It preserves FIFO order and transfers ownership. It does not own peer credit or debt.
2. The **background per-call send queue** owns peer-granted credit, pending batches, and batch-level debt reconciliation. It is accessed by the background event-loop thread.

The context passes each record batch to the background queue as received. It supplies the serialized buffer size and serialized buffer bytes per row. The queue uses the total for budget accounting and returns zero-copy, row-aligned slices. Its default slice target is 4 MiB and callers can configure it through the queue constructor. A row larger than the target is indivisible and may be emitted alone as an oversized slice.

**Budget and batch flow across the queues:**

```mermaid
sequenceDiagram
    participant P as Peer
    participant B as Background I/O thread
    participant S as Per-call send queue
    participant X as Cross-thread outbound queue
    participant C as Context / worker
    P->>B: next_send_budget
    B->>S: add peer credit
    S->>B: credit remaining after debt
    B-->>C: publish admission budget
    C->>C: sum column buffer sizes
    C->>X: batch + size + budget consumed
    X->>B: dequeue outbound message
    B->>S: enqueue batch + size + reported consumption
    S->>B: row slice when ready
    B->>P: batch payload
```

## Accounting model

The context measures the batch size in bytes and consumes that size from its accumulated admission budget. If the batch is larger than the budget, it consumes the remaining budget and sets its budget to zero. It sends the measured batch size and amount consumed with the batch through the cross-thread outbound queue. The background send queue uses this metadata to calculate excess batch bytes as debt; it does not size the batch again. New peer credit pays debt first, and the send queue returns only the surplus to the context. The context accumulates returned budget for later sends.

Let `A` be the context's budget immediately before sending, `C` the amount it reports consumed, and `B` the serialized buffer size it reports. The context reports `C = min(A, B)` and retains `A - C` as its budget.

The send queue records `max(0, B - C)` as batch-level debt. Peer credit pays queued debt in FIFO order. It emits row-aligned slices up to the configured slice target and available batch budget, including a single row that is itself larger than either limit. Credit left after paying queued debt becomes context admission budget. The end-of-group marker is set only on the final slice of a logical batch.

The first logical batch in a direction retains the protocol's existing no-credit exception and does not create debt. Empty batches have a zero buffer size and consume no byte credit.

## Worked example

Assume the context has 100 bytes of budget and sends a 130-byte batch. It consumes the 100 bytes available and reports 100 consumed, leaving its budget at zero. The send queue records 30 bytes of debt and keeps the batch pending. Later peer credit of 70 bytes pays that debt first, making the batch ready and leaving 40 bytes for the context.

| Event | Allowance / peer credit | Batch bytes | Reported consumed | Debt after event | Credit returned to context |
|---|---:|---:|---:|---:|---:|
| Context submits batch | 100 | 130 | 100 consumed | 30 | 0 |
| Peer grants more credit | 70 | — | — | 0 | 40 |

**Context budget state machine:**

```mermaid
stateDiagram-v2
    [*] --> Sending: budget available or first-batch exemption
    Sending --> Sending: send batch / budget remains
    Sending --> WaitingForBudget: budget reaches zero
    WaitingForBudget --> Sending: positive budget returned by background
```

The context accumulates each budget grant returned by the background send queue. Sending a batch consumes `min(batch size, available context budget)`; a batch larger than the available budget consumes the remainder and causes the send queue to account for the excess as debt.

## Send queue budget state machine

```mermaid
stateDiagram-v2
    [*] --> Ready: peer credit received
    Ready --> InDebt: batch exceeds context-accounted consumption
    InDebt --> InDebt: new credit <= debt / reduce debt
    InDebt --> Ready: new credit > debt / clear debt, return surplus
    Ready --> Ready: reconcile batch / return unused credit
```

## Queue interface sketch

The send queue receives measured total and per-row sizes from the context, retains batches, and returns zero-copy row-aligned slices. The constructor configures the maximum target size for each slice; the default is 4 MiB.

```cpp
struct RecordBatchSlice
{
    std::shared_ptr<const arrow::RecordBatch> record_batch;
    std::uint64_t buffer_bytes{};
    bool is_end_of_group{};
};

class RecordBatchSendQueueInterface
{
public:
    virtual void enqueue_batch(
        const std::shared_ptr<const arrow::RecordBatch>& record_batch,
        std::uint64_t serialized_buffer_bytes,
        std::uint64_t consumed_budget_bytes,
        std::span<const std::uint64_t> row_buffer_bytes,
        bool is_end_of_group) = 0;

    virtual std::uint32_t add_send_budget(std::uint32_t budget_bytes) noexcept = 0;
    virtual std::optional<RecordBatchSlice> dequeue_slice() = 0;
    virtual bool empty() const noexcept = 0;
    virtual std::uint64_t available_budget() const noexcept = 0;
};

class RecordBatchSendQueueImpl
{
public:
    explicit RecordBatchSendQueueImpl(
        std::uint64_t slice_size_bytes = 4U * 1024U * 1024U);
};
```
