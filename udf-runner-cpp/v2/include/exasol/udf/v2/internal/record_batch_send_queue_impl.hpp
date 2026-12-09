#pragma once

#include <exasol/udf/v2/internal/record_batch_row_value_size_calculator.hpp>
#include <exasol/udf/v2/internal/record_batch_send_queue_interface.hpp>

#include <deque>

namespace exasol::udf::v2::internal
{

/// FIFO, byte-budgeted queue that returns zero-copy Arrow row slices.
class RecordBatchSendQueueImpl final : public RecordBatchSendQueueInterface
{
public:
    static constexpr std::uint64_t default_slice_size_bytes = 4U * 1024U * 1024U;

    explicit RecordBatchSendQueueImpl(
        const RecordBatchRowValueSizeCalculatorInterface& row_value_size_calculator,
        std::uint64_t slice_size_bytes = default_slice_size_bytes) noexcept
        : row_value_size_calculator_(row_value_size_calculator), slice_size_bytes_(slice_size_bytes)
    {
    }

    void enqueue_batch(const std::shared_ptr<const arrow::RecordBatch>& record_batch,
                       std::uint64_t record_batch_value_size_bytes,
                       bool is_end_of_group) override;
    [[nodiscard]] std::uint32_t add_send_budget(std::uint32_t budget_bytes) noexcept override;
    [[nodiscard]] std::optional<RecordBatchSlice> dequeue_slice() override;
    [[nodiscard]] bool empty() const noexcept override;

private:
    struct PendingBatch
    {
        std::shared_ptr<const arrow::RecordBatch> record_batch;
        std::int64_t next_row{};
        bool is_end_of_group{};
        bool is_first_batch{};
    };

    // Batches awaiting dequeue, in enqueue order.
    std::deque<PendingBatch> pending_batches_;
    // Calculator used to size rows as they are considered for slicing.
    const RecordBatchRowValueSizeCalculatorInterface& row_value_size_calculator_;
    // Target value-byte limit for each slice; a single large row may exceed it.
    std::uint64_t slice_size_bytes_;
    // Budget returned to the context and still available for later enqueues.
    std::uint64_t available_budget_{};
    // Budget already consumed by enqueued batches and available to send their rows.
    std::uint64_t queued_send_budget_{};
    // Enqueued value bytes not covered by available_budget_; new peer credit pays this first.
    std::uint64_t queued_debt_{};
    // Tracks whether the first nonempty batch has been enqueued for the no-credit exemption.
    bool first_batch_enqueued_{};
};

} // namespace exasol::udf::v2::internal
