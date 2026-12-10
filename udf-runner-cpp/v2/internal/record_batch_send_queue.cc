#include <exasol/udf/v2/internal/record_batch_send_queue_impl.hpp>

#include <exasol/udf/v2/assert.hpp>

#include <algorithm>
#include <limits>
#include <utility>

namespace exasol::udf::v2::internal
{

void RecordBatchSendQueueImpl::enqueue_batch(
    const std::shared_ptr<const arrow::RecordBatch>& record_batch,
    const std::uint64_t record_batch_value_size_bytes,
    const bool is_end_of_group)
{
    EXASOL_UDF_ASSERT(record_batch != nullptr);
    const bool has_rows = record_batch->num_rows() > 0;
    EXASOL_UDF_ASSERT(has_rows || record_batch_value_size_bytes == 0);
    const auto consumed_budget_bytes = std::min(record_batch_value_size_bytes, available_budget_);
    const bool is_first_batch        = has_rows && !first_batch_enqueued_;
    if (has_rows && !is_first_batch)
    {
        queued_batch_debt_bytes_ += record_batch_value_size_bytes - consumed_budget_bytes;
    }
    queued_batch_budget_bytes_ += consumed_budget_bytes;

    pending_batches_.push_back({.record_batch    = record_batch,
                                .next_row        = 0,
                                .is_end_of_group = is_end_of_group,
                                .is_first_batch  = is_first_batch});
    available_budget_ -= consumed_budget_bytes;
    if (has_rows)
    {
        first_batch_enqueued_ = true;
    }
}

std::uint32_t RecordBatchSendQueueImpl::add_send_budget(const std::uint32_t budget_bytes) noexcept
{
    auto remaining_credit = static_cast<std::uint64_t>(budget_bytes);
    const auto debt_paid  = std::min(remaining_credit, queued_batch_debt_bytes_);
    queued_batch_debt_bytes_ -= debt_paid;
    queued_batch_budget_bytes_ += debt_paid;
    remaining_credit -= debt_paid;

    const auto max_budget   = std::numeric_limits<std::uint64_t>::max();
    const auto added_budget = std::min(remaining_credit, max_budget - available_budget_);
    available_budget_ += added_budget;
    return static_cast<std::uint32_t>(added_budget);
}

std::optional<RecordBatchSlice> RecordBatchSendQueueImpl::dequeue_slice()
{
    while (!pending_batches_.empty() && pending_batches_.front().record_batch->num_rows() == 0)
    {
        pending_batches_.pop_front();
    }
    if (pending_batches_.empty() || slice_size_bytes_ == 0)
    {
        return std::nullopt;
    }

    auto& pending_batch      = pending_batches_.front();
    const auto& record_batch = *pending_batch.record_batch;
    const auto num_rows      = record_batch.num_rows();

    const auto slice_limit          = pending_batch.is_first_batch
                                          ? slice_size_bytes_
                                          : std::min(slice_size_bytes_, queued_batch_budget_bytes_);
    const auto row_value_size_bytes = [&](const std::int64_t row) {
        return row_value_size_calculator_.calculate_row_value_size_bytes(record_batch, row);
    };
    if (slice_limit == 0 && row_value_size_bytes(pending_batch.next_row) > 0)
    {
        return std::nullopt;
    }
    auto slice_buffer_bytes = std::uint64_t{0};
    auto slice_rows         = std::int64_t{0};
    const auto first_row    = pending_batch.next_row;

    while (pending_batch.next_row + slice_rows < num_rows)
    {
        const auto row       = pending_batch.next_row + slice_rows;
        const auto row_bytes = row_value_size_bytes(row);
        if (row_bytes > slice_limit - slice_buffer_bytes)
        {
            // A row larger than the limit must make progress by itself. When
            // the slice already has rows, leave the crossing row for next time.
            if (slice_rows == 0)
            {
                slice_buffer_bytes += row_bytes;
                ++slice_rows;
            }
            break;
        }

        slice_buffer_bytes += row_bytes;
        ++slice_rows;
    }

    pending_batch.next_row += slice_rows;
    const bool is_final_slice  = pending_batch.next_row == num_rows;
    const bool is_end_of_group = is_final_slice && pending_batch.is_end_of_group;
    auto record_batch_slice    = pending_batch.record_batch->Slice(first_row, slice_rows);

    const auto consumed_budget = std::min(slice_buffer_bytes, queued_batch_budget_bytes_);
    queued_batch_budget_bytes_ -= consumed_budget;
    if (!pending_batch.is_first_batch)
    {
        const auto forgiven_debt =
            std::min(slice_buffer_bytes - consumed_budget, queued_batch_debt_bytes_);
        queued_batch_debt_bytes_ -= forgiven_debt;
    }

    if (is_final_slice)
    {
        pending_batches_.pop_front();
    }

    return RecordBatchSlice{.record_batch    = std::move(record_batch_slice),
                            .is_end_of_group = is_end_of_group};
}

bool RecordBatchSendQueueImpl::empty() const noexcept
{
    return pending_batches_.empty();
}

} // namespace exasol::udf::v2::internal
