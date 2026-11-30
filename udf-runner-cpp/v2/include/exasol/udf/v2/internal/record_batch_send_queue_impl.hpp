#pragma once

#include <exasol/udf/v2/internal/record_batch_send_queue_interface.hpp>

#include <deque>

namespace exasol::udf::v2::internal
{

/// FIFO, byte-budgeted queue that returns ready Arrow record batches.
class RecordBatchSendQueueImpl final : public RecordBatchSendQueueInterface
{
public:
    [[nodiscard]] arrow::Status enqueue_batch(
        const std::shared_ptr<const arrow::RecordBatch>& record_batch,
        std::uint64_t serialized_buffer_bytes,
        std::uint64_t consumed_budget_bytes,
        bool is_end_of_group) override;
    [[nodiscard]] std::uint32_t add_send_budget(std::uint32_t budget_bytes) noexcept override;
    [[nodiscard]] std::optional<RecordBatchSendQueueEntry> dequeue_batch() override;
    [[nodiscard]] bool empty() const noexcept override;
    [[nodiscard]] std::uint64_t available_budget() const noexcept override;

private:
    struct PendingBatch
    {
        std::shared_ptr<const arrow::RecordBatch> record_batch;
        std::uint64_t buffer_bytes{};
        std::uint64_t remaining_debt{};
        bool is_end_of_group{};
    };

    std::deque<PendingBatch> pending_batches_;
    std::uint64_t available_budget_{};
    bool first_batch_enqueued_{};
};

} // namespace exasol::udf::v2::internal
