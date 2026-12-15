# Send Budget Reconciliation

## Purpose and queue boundaries

This design describes how context-side batch admission and background-side peer credit accounting fit together. Two distinct queues are involved:

1. The **cross-thread outbound queue** carries each record batch and its value size from the worker/context thread to the background I/O thread. It preserves FIFO order and transfers ownership. It does not own peer credit or debt.
2. The **background per-call send queue** owns peer-granted credit, pending batches, and aggregate debt reconciliation. It is accessed by the background event-loop thread.

The context supplies each record batch and its value size to the background queue. The queue uses an injected row-value-size calculator when it reaches rows for slicing. The calculator counts physical value bytes only: fixed-width values contribute their width per row, booleans contribute one byte per row, and strings or binary values contribute their payload length without a length prefix. For null rows, any physical value-buffer bytes are counted as well. Arrow offsets, validity bitmaps, and other metadata are excluded. Row and whole-batch calculations use the same accounting; whole-batch calculations may be optimized by column. Dictionary, nested, and other unsupported Arrow types violate the calculator's contract. The queue uses the supplied total for budget accounting and returns zero-copy, row-aligned slices. Its default slice target is 4 MiB and callers can configure it through the queue constructor. A row larger than the target is indivisible and may be emitted alone as an oversized slice.

The queue currently retains Arrow C++ record batches. Arena-backed batches need an ownership wrapper that keeps their allocator alive for as long as queued batches and emitted slices reference its buffers. When the arena-aware `RecordBatchWrapper` from [PR #147](https://github.com/exasol/udf-runner-cpp/pull/147) is integrated, the queue's ownership and slice result types must preserve that wrapper's releaser; a bare shared pointer to `arrow::RecordBatch` is not sufficient for that case.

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
    C->>X: batch + value size
    X->>B: dequeue batch and value size
    B->>S: enqueue batch with value size
    S->>B: row slice when ready
    B->>P: batch payload
```

## Accounting model

The context calculates each batch's value size with the same accounting as the row-value-size calculator. At enqueue, the background send queue consumes `min(batch value size, available budget)` and adds any excess to aggregate debt. New peer credit pays that debt first, and the send queue returns only the surplus to the context. The context accumulates returned budget for later sends.

Let `A` be the send queue's available budget immediately before enqueue, and `B` the batch's value size. The queue consumes `min(A, B)` and retains `A - min(A, B)` as available budget.

The send queue records `B - min(A, B)` as aggregate queued debt and keeps sendable batch budget independently from the pending batches. Peer credit pays that debt first; credit that pays debt becomes available to dequeue slices, while surplus credit becomes context admission budget. Slices use the shared sendable budget in FIFO batch order, up to the configured slice target. A single row larger than either limit can be emitted alone. Any row-boundary overshoot for a non-first batch reduces aggregate queued debt; the first batch retains the protocol's no-credit exception. The end-of-group marker is set only on the final slice of a logical batch.

The first logical batch in a direction retains the protocol's existing no-credit exception and does not create debt. Empty batches have a zero value size and consume no byte credit.

## Worked example

Assume the send queue has 100 bytes of available budget and receives a batch with 130 value bytes. It consumes the 100 bytes available, records 30 bytes of debt, and keeps the batch pending. Later peer credit of 70 bytes pays that debt first, making the batch ready and leaving 40 bytes for the context.

| Event | Allowance / peer credit | Batch value bytes | Budget consumed | Debt after event | Credit returned to context |
|---|---:|---:|---:|---:|---:|
| Queue receives batch | 100 | 130 | 100 | 30 | 0 |
| Peer grants more credit | 70 | — | — | 0 | 40 |

**Context budget state machine:**

```mermaid
stateDiagram-v2
    [*] --> Sending: budget available or first-batch exemption
    Sending --> Sending: send batch / budget remains
    Sending --> WaitingForBudget: budget reaches zero
    WaitingForBudget --> Sending: positive budget returned by background
```

The context accumulates each budget grant returned by the background send queue. The send queue maintains the corresponding available budget and consumes `min(batch value size, available budget)` at enqueue; a batch larger than that budget creates debt for the excess.

## Send queue budget state machine

```mermaid
stateDiagram-v2
    [*] --> Ready: peer credit received
    Ready --> InDebt: batch exceeds available budget
    InDebt --> InDebt: new credit <= debt / reduce debt
    InDebt --> Ready: new credit > debt / clear debt, return surplus
    Ready --> Ready: reconcile batch / return unused credit
```

## Queue interface sketch

The context supplies the summed batch value size. The send queue consumes available budget up to that size, retains batches, calculates row value sizes as it slices, and returns zero-copy row-aligned slices. A `RecordBatchSizeCalculatorInterface` provides both per-row and whole-batch calculations with aligned accounting; implementations can calculate the whole batch more efficiently than summing row calculations. The queue uses the row method while slicing. The constructor configures the maximum target size for each slice; the default is 4 MiB.

```cpp
std::uint64_t calculate_record_batch_value_size_bytes(
    const arrow::RecordBatch& record_batch);

struct RecordBatchSlice
{
    std::shared_ptr<const arrow::RecordBatch> record_batch;
    bool is_end_of_group{};
};

class RecordBatchSizeCalculatorInterface
{
public:
    virtual ~RecordBatchSizeCalculatorInterface() = default;
    virtual std::uint64_t calculate_row_value_size_bytes(
        const arrow::RecordBatch& record_batch, std::int64_t row) const = 0;
    virtual std::uint64_t calculate_batch_value_size_bytes(
        const arrow::RecordBatch& record_batch) const = 0;
};

class RecordBatchSendQueueInterface
{
public:
    virtual void enqueue_batch(
        const std::shared_ptr<const arrow::RecordBatch>& record_batch,
        std::uint64_t record_batch_value_size_bytes,
        bool is_end_of_group) = 0;

    virtual std::uint32_t add_send_budget(std::uint32_t budget_bytes) noexcept = 0;
    virtual std::optional<RecordBatchSlice> dequeue_slice() = 0;
    virtual bool empty() const noexcept = 0;
};

class RecordBatchSendQueueImpl
{
public:
    explicit RecordBatchSendQueueImpl(
        const RecordBatchSizeCalculatorInterface& size_calculator,
        std::uint64_t slice_size_bytes = 4U * 1024U * 1024U);
};
```
