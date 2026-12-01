#pragma once

#include <arrow/record_batch.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace exasol::udf::v2::internal
{

struct RecordBatchSlice
{
    std::shared_ptr<const arrow::RecordBatch> record_batch;
    std::uint64_t buffer_bytes{};
    bool is_end_of_group{};
};

/// Per-call queue for logical Arrow record batches waiting on peer send credit.
class RecordBatchSendQueueInterface
{
public:
    virtual ~RecordBatchSendQueueInterface() = default;

    RecordBatchSendQueueInterface(const RecordBatchSendQueueInterface&)            = delete;
    RecordBatchSendQueueInterface& operator=(const RecordBatchSendQueueInterface&) = delete;
    RecordBatchSendQueueInterface(RecordBatchSendQueueInterface&&)                 = delete;
    RecordBatchSendQueueInterface& operator=(RecordBatchSendQueueInterface&&)      = delete;

    /// Adds a record batch to the queue.
    ///
    /// `serialized_buffer_bytes` is the measured serialized buffer size of the
    /// batch. `row_buffer_bytes` contains the corresponding serialized size of
    /// each row. The context sends these with `consumed_budget_bytes`, the
    /// context budget already charged for the batch. The queue uses row sizes
    /// to return zero-copy row-aligned slices. The caller must provide a non-null
    /// batch, one row size per row, a row-size sum equal to the total, and a
    /// consumed budget no greater than the batch size or available budget.
    virtual void enqueue_batch(const std::shared_ptr<const arrow::RecordBatch>& record_batch,
                               std::uint64_t serialized_buffer_bytes,
                               std::uint64_t consumed_budget_bytes,
                               std::span<const std::uint64_t> row_buffer_bytes,
                               bool is_end_of_group) = 0;

    /// Adds peer credit, paying queued batch debt before returning any surplus.
    /// The return value is the new budget allowance to publish to the context;
    /// that allowance is also added to `available_budget()`.
    [[nodiscard]] virtual std::uint32_t add_send_budget(std::uint32_t budget_bytes) noexcept = 0;

    /// Removes the next row-aligned slice when it is ready to send.
    ///
    /// The first logical batch may be emitted without credit. A single row larger
    /// than the slice or available-budget limit can be emitted as
    /// oversubscription. A null result means the queue is empty or needs more
    /// credit.
    [[nodiscard]] virtual std::optional<RecordBatchSlice> dequeue_slice() = 0;

    [[nodiscard]] virtual bool empty() const noexcept = 0;
    /// Returns the context admission budget not yet charged to an enqueued batch.
    [[nodiscard]] virtual std::uint64_t available_budget() const noexcept = 0;

protected:
    RecordBatchSendQueueInterface() = default;
};

} // namespace exasol::udf::v2::internal
