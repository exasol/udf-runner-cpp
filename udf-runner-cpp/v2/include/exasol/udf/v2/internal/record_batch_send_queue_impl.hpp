#pragma once

#include <exasol/udf/v2/internal/record_batch_send_queue_interface.hpp>

#include <deque>
#include <vector>

namespace exasol::udf::v2::internal
{

/// FIFO, byte-budgeted queue that returns zero-copy Arrow row slices.
class RecordBatchSendQueueImpl final : public RecordBatchSendQueueInterface
{
public:
    static constexpr std::uint64_t DEFAULT_SLICE_SIZE_BYTES = 4U * 1024U * 1024U;

    explicit RecordBatchSendQueueImpl(
        std::uint64_t slice_size_bytes = DEFAULT_SLICE_SIZE_BYTES) noexcept
        : slice_size_bytes_(slice_size_bytes)
    {
    }

    void enqueue_batch(const std::shared_ptr<const arrow::RecordBatch>& record_batch,
                       std::uint64_t serialized_buffer_bytes,
                       std::uint64_t consumed_budget_bytes,
                       std::span<const std::uint64_t> row_buffer_bytes,
                       bool is_end_of_group) override;
    [[nodiscard]] std::uint32_t add_send_budget(std::uint32_t budget_bytes) noexcept override;
    [[nodiscard]] std::optional<RecordBatchSlice> dequeue_slice() override;
    [[nodiscard]] bool empty() const noexcept override;
    [[nodiscard]] std::uint64_t available_budget() const noexcept override;

private:
    struct PendingBatch
    {
        std::shared_ptr<const arrow::RecordBatch> record_batch;
        std::vector<std::uint64_t> row_buffer_bytes;
        std::uint64_t remaining_buffer_bytes{};
        std::uint64_t remaining_batch_budget{};
        std::uint64_t remaining_debt{};
        std::int64_t next_row{};
        bool is_end_of_group{};
        bool is_first_batch{};
    };

    std::deque<PendingBatch> pending_batches_;
    std::uint64_t slice_size_bytes_;
    std::uint64_t available_budget_{};
    bool first_batch_enqueued_{};
};

} // namespace exasol::udf::v2::internal
