#include <exasol/udf/v2/internal/record_batch_send_queue_impl.hpp>

#include <algorithm>
#include <limits>

namespace exasol::udf::v2::internal
{

arrow::Status RecordBatchSendQueueImpl::enqueue_batch(
    const std::shared_ptr<const arrow::RecordBatch>& record_batch,
    const std::uint64_t serialized_buffer_bytes,
    const std::uint64_t consumed_budget_bytes,
    const bool is_end_of_group)
{
    if (!record_batch)
    {
        return arrow::Status::Invalid("Cannot enqueue a null record batch");
    }

    if (consumed_budget_bytes > serialized_buffer_bytes)
    {
        return arrow::Status::Invalid("Consumed budget cannot exceed the serialized batch size");
    }

    if (consumed_budget_bytes > available_budget_)
    {
        return arrow::Status::Invalid("Consumed budget exceeds the available context budget");
    }

    const bool is_first_batch = !first_batch_enqueued_;
    const auto batch_debt = is_first_batch ? 0 : serialized_buffer_bytes - consumed_budget_bytes;

    pending_batches_.push_back({.record_batch    = record_batch,
                                .buffer_bytes    = serialized_buffer_bytes,
                                .remaining_debt  = batch_debt,
                                .is_end_of_group = is_end_of_group});
    available_budget_ -= consumed_budget_bytes;
    first_batch_enqueued_ = true;
    return arrow::Status::OK();
}

std::uint32_t RecordBatchSendQueueImpl::add_send_budget(const std::uint32_t budget_bytes) noexcept
{
    auto remaining_credit = static_cast<std::uint64_t>(budget_bytes);
    for (auto& pending_batch : pending_batches_)
    {
        const auto debt_paid = std::min(remaining_credit, pending_batch.remaining_debt);
        pending_batch.remaining_debt -= debt_paid;
        remaining_credit -= debt_paid;
        if (remaining_credit == 0)
        {
            break;
        }
    }

    const auto max_budget   = std::numeric_limits<std::uint64_t>::max();
    const auto added_budget = std::min(remaining_credit, max_budget - available_budget_);
    available_budget_ += added_budget;
    return static_cast<std::uint32_t>(added_budget);
}

std::optional<RecordBatchSendQueueEntry> RecordBatchSendQueueImpl::dequeue_batch()
{
    if (pending_batches_.empty())
    {
        return std::nullopt;
    }

    const auto& pending_batch = pending_batches_.front();
    if (pending_batch.remaining_debt > 0)
    {
        return std::nullopt;
    }

    auto result = RecordBatchSendQueueEntry{.record_batch    = pending_batch.record_batch,
                                            .buffer_bytes    = pending_batch.buffer_bytes,
                                            .is_end_of_group = pending_batch.is_end_of_group};
    pending_batches_.pop_front();
    return result;
}

bool RecordBatchSendQueueImpl::empty() const noexcept
{
    return pending_batches_.empty();
}

std::uint64_t RecordBatchSendQueueImpl::available_budget() const noexcept
{
    return available_budget_;
}

} // namespace exasol::udf::v2::internal
