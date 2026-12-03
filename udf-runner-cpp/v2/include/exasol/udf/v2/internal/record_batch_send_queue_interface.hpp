#pragma once

#include <arrow/record_batch.h>

#include <cstdint>
#include <memory>
#include <optional>

namespace exasol::udf::v2::internal
{

struct RecordBatchSlice
{
    std::shared_ptr<const arrow::RecordBatch> record_batch;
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
    /// The queue calculates the batch size from its Arrow column buffers and
    /// consumes available budget up to that size. It calculates row costs while
    /// slicing and accounts for value, offset, and validity buffers.
    /// Arrow slices may retain backing buffers containing bytes outside their
    /// visible rows; the queue accounts for those bytes on the final row.
    /// The caller must provide a non-null batch.
    virtual void enqueue_batch(const std::shared_ptr<const arrow::RecordBatch>& record_batch,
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

    /// Returns whether the queue contains no pending record batches.
    [[nodiscard]] virtual bool empty() const noexcept = 0;
    /// Returns the context admission budget not yet charged to an enqueued batch.
    [[nodiscard]] virtual std::uint64_t available_budget() const noexcept = 0;

protected:
    RecordBatchSendQueueInterface() = default;
};

} // namespace exasol::udf::v2::internal
