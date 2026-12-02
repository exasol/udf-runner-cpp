#include <exasol/udf/v2/internal/record_batch_send_queue_impl.hpp>

#include <exasol/udf/v2/assert.hpp>

#include <arrow/array.h>
#include <arrow/array/data.h>
#include <arrow/scalar.h>

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace exasol::udf::v2::internal
{
namespace
{

    std::uint64_t array_buffer_bytes(const arrow::ArrayData& array_data)
    {
        auto buffer_bytes = std::uint64_t{0};
        for (const auto& buffer : array_data.buffers)
        {
            if (buffer != nullptr)
            {
                EXASOL_UDF_ASSERT(buffer->size() >= 0);
                buffer_bytes += static_cast<std::uint64_t>(buffer->size());
            }
        }
        for (const auto& child_data : array_data.child_data)
        {
            buffer_bytes += array_buffer_bytes(*child_data);
        }
        return buffer_bytes;
    }

    std::uint64_t record_batch_buffer_bytes(const arrow::RecordBatch& record_batch)
    {
        auto buffer_bytes = std::uint64_t{0};
        for (const auto& column : record_batch.columns())
        {
            buffer_bytes += array_buffer_bytes(*column->data());
        }
        return buffer_bytes;
    }

    std::uint64_t row_buffer_bytes(const arrow::Array& array, const std::int64_t row)
    {
        const auto type_id   = array.type_id();
        const auto width     = array.type()->byte_width();
        const auto bit_index = array.offset() + row;
        if (width > 0)
        {
            auto row_bytes = static_cast<std::uint64_t>(width);
            if (array.null_count() > 0 && (row == 0 || bit_index % 8 == 0))
            {
                ++row_bytes;
            }
            return row_bytes;
        }

        if (type_id == arrow::Type::BOOL)
        {
            return static_cast<std::uint64_t>(row == 0 || bit_index % 8 == 0) +
                   static_cast<std::uint64_t>(array.null_count() > 0 &&
                                              (row == 0 || bit_index % 8 == 0));
        }

        if (type_id == arrow::Type::STRUCT)
        {
            auto row_bytes = static_cast<std::uint64_t>(array.null_count() > 0 &&
                                                        (row == 0 || bit_index % 8 == 0));
            for (const auto& child_data : array.data()->child_data)
            {
                const auto child = arrow::MakeArray(child_data)->Slice(array.offset() + row, 1);
                row_bytes += row_buffer_bytes(*child, 0);
            }
            return row_bytes;
        }

        if (type_id == arrow::Type::FIXED_SIZE_LIST)
        {
            const auto fixed_list_type =
                std::static_pointer_cast<arrow::FixedSizeListType>(array.type());
            auto row_bytes         = static_cast<std::uint64_t>(array.null_count() > 0 &&
                                                                (row == 0 || bit_index % 8 == 0));
            const auto list_size   = static_cast<std::int64_t>(fixed_list_type->list_size());
            const auto child_start = (array.offset() + row) * list_size;
            const auto child =
                arrow::MakeArray(array.data()->child_data[0])->Slice(child_start, list_size);
            for (auto child_row = std::int64_t{0}; child_row < child->length(); ++child_row)
            {
                row_bytes += row_buffer_bytes(*child, child_row);
            }
            return row_bytes;
        }

        std::int64_t list_offset_width = 0;
        switch (type_id)
        {
            case arrow::Type::LIST:
            case arrow::Type::MAP:
                list_offset_width = 4;
                break;
            case arrow::Type::LARGE_LIST:
                list_offset_width = 8;
                break;
            default:
                break;
        }
        if (list_offset_width > 0)
        {
            const auto offset_index  = array.offset() + row;
            std::int64_t child_begin = 0;
            std::int64_t child_end   = 0;
            if (list_offset_width == 4)
            {
                const auto* offsets = array.data()->buffers[1]->data_as<std::int32_t>();
                child_begin         = offsets[offset_index];
                child_end           = offsets[offset_index + 1];
            }
            else
            {
                const auto* offsets = array.data()->buffers[1]->data_as<std::int64_t>();
                child_begin         = offsets[offset_index];
                child_end           = offsets[offset_index + 1];
            }

            auto row_bytes = static_cast<std::uint64_t>(list_offset_width);
            if (offset_index == 0)
            {
                row_bytes += static_cast<std::uint64_t>(list_offset_width);
            }
            if (array.null_count() > 0 && (row == 0 || bit_index % 8 == 0))
            {
                ++row_bytes;
            }
            const auto child = arrow::MakeArray(array.data()->child_data[0])
                                   ->Slice(child_begin, child_end - child_begin);
            for (auto child_row = std::int64_t{0}; child_row < child->length(); ++child_row)
            {
                row_bytes += row_buffer_bytes(*child, child_row);
            }
            return row_bytes;
        }

        std::int64_t offset_width = 0;
        switch (type_id)
        {
            case arrow::Type::BINARY:
            case arrow::Type::STRING:
                offset_width = 4;
                break;
            case arrow::Type::LARGE_BINARY:
            case arrow::Type::LARGE_STRING:
                offset_width = 8;
                break;
            default:
                break;
        }
        if (offset_width > 0)
        {
            const auto scalar_result = array.GetScalar(row);
            if (!scalar_result.ok())
            {
                throw std::runtime_error(scalar_result.status().ToString());
            }
            const auto* binary_scalar =
                dynamic_cast<const arrow::BaseBinaryScalar*>(scalar_result->get());
            EXASOL_UDF_ASSERT(binary_scalar != nullptr);
            auto row_bytes = static_cast<std::uint64_t>(offset_width);
            if (row == 0)
            {
                row_bytes += static_cast<std::uint64_t>(offset_width);
            }
            if (binary_scalar->is_valid)
            {
                EXASOL_UDF_ASSERT(binary_scalar->value != nullptr);
                row_bytes += static_cast<std::uint64_t>(binary_scalar->value->size());
            }
            if (array.null_count() > 0 && (row == 0 || bit_index % 8 == 0))
            {
                ++row_bytes;
            }
            return row_bytes;
        }

        // TODO(question): Which additional Arrow types does the runner support?
        // Add type-specific recursive sizing for them before relying on precise
        // per-row budgets; this fallback is only an even-share estimate.
        const auto buffer_bytes = array_buffer_bytes(*array.data());
        const auto rows         = static_cast<std::uint64_t>(array.length());
        const auto row_index    = static_cast<std::uint64_t>(row);
        return buffer_bytes / rows + static_cast<std::uint64_t>(row_index < buffer_bytes % rows);
    }

    std::uint64_t row_buffer_bytes(const arrow::RecordBatch& record_batch, const std::int64_t row)
    {
        auto total = std::uint64_t{0};
        for (const auto& column : record_batch.columns())
        {
            total += row_buffer_bytes(*column, row);
        }
        return total;
    }

    std::vector<std::uint64_t> record_batch_row_buffer_bytes(const arrow::RecordBatch& record_batch,
                                                             const std::uint64_t total_buffer_bytes)
    {
        auto row_bytes =
            std::vector<std::uint64_t>(static_cast<std::size_t>(record_batch.num_rows()));
        auto calculated_total = std::uint64_t{0};
        for (auto row = std::int64_t{0}; row < record_batch.num_rows(); ++row)
        {
            row_bytes[static_cast<std::size_t>(row)] = row_buffer_bytes(record_batch, row);
            calculated_total += row_bytes[static_cast<std::size_t>(row)];
        }

        // Normalize shared bitmap bytes and backing-buffer bytes outside visible
        // slices so the per-row values always sum to the queue's batch size.
        if (calculated_total <= total_buffer_bytes)
        {
            if (!row_bytes.empty())
            {
                row_bytes.back() += total_buffer_bytes - calculated_total;
            }
        }
        else
        {
            auto excess = calculated_total - total_buffer_bytes;
            for (auto row = row_bytes.rbegin(); row != row_bytes.rend() && excess > 0; ++row)
            {
                const auto adjustment = std::min(*row, excess);
                *row -= adjustment;
                excess -= adjustment;
            }
            EXASOL_UDF_ASSERT(excess == 0);
        }
        return row_bytes;
    }

} // namespace

void RecordBatchSendQueueImpl::enqueue_batch(
    const std::shared_ptr<const arrow::RecordBatch>& record_batch, const bool is_end_of_group)
{
    EXASOL_UDF_ASSERT(record_batch != nullptr);

    const auto serialized_buffer_bytes = record_batch_buffer_bytes(*record_batch);
    const auto consumed_budget_bytes   = std::min(serialized_buffer_bytes, available_budget_);
    auto row_costs = record_batch_row_buffer_bytes(*record_batch, serialized_buffer_bytes);

    const bool is_first_batch = !first_batch_enqueued_;
    const auto batch_debt =
        is_first_batch ? std::uint64_t{0} : serialized_buffer_bytes - consumed_budget_bytes;

    pending_batches_.push_back({.record_batch           = record_batch,
                                .row_buffer_bytes       = std::move(row_costs),
                                .remaining_buffer_bytes = serialized_buffer_bytes,
                                .remaining_batch_budget = consumed_budget_bytes,
                                .remaining_debt         = batch_debt,
                                .next_row               = 0,
                                .is_end_of_group        = is_end_of_group,
                                .is_first_batch         = is_first_batch});
    available_budget_ -= consumed_budget_bytes;
    first_batch_enqueued_ = true;
}

std::uint32_t RecordBatchSendQueueImpl::add_send_budget(const std::uint32_t budget_bytes) noexcept
{
    auto remaining_credit = static_cast<std::uint64_t>(budget_bytes);
    for (auto& pending_batch : pending_batches_)
    {
        const auto debt_paid = std::min(remaining_credit, pending_batch.remaining_debt);
        pending_batch.remaining_debt -= debt_paid;
        pending_batch.remaining_batch_budget += debt_paid;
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

std::optional<RecordBatchSlice> RecordBatchSendQueueImpl::dequeue_slice()
{
    if (pending_batches_.empty() || slice_size_bytes_ == 0)
    {
        return std::nullopt;
    }

    auto& pending_batch = pending_batches_.front();
    const auto num_rows = pending_batch.record_batch->num_rows();
    if (num_rows == 0)
    {
        const auto record_batch_slice = pending_batch.record_batch->Slice(0, 0);
        const auto is_end_of_group    = pending_batch.is_end_of_group;
        pending_batches_.pop_front();
        return RecordBatchSlice{.record_batch    = record_batch_slice,
                                .is_end_of_group = is_end_of_group};
    }

    const auto slice_limit =
        pending_batch.is_first_batch
            ? slice_size_bytes_
            : std::min(slice_size_bytes_, pending_batch.remaining_batch_budget);
    if (slice_limit == 0 && pending_batch.remaining_buffer_bytes > 0)
    {
        return std::nullopt;
    }
    auto slice_buffer_bytes = std::uint64_t{0};
    auto slice_rows         = std::int64_t{0};
    const auto first_row    = pending_batch.next_row;

    while (pending_batch.next_row + slice_rows < num_rows)
    {
        const auto row       = pending_batch.next_row + slice_rows;
        const auto row_bytes = pending_batch.row_buffer_bytes[static_cast<std::size_t>(row)];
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
    pending_batch.remaining_buffer_bytes -= slice_buffer_bytes;
    const bool is_final_slice  = pending_batch.next_row == num_rows;
    const bool is_end_of_group = is_final_slice && pending_batch.is_end_of_group;
    EXASOL_UDF_ASSERT(!is_final_slice || pending_batch.remaining_buffer_bytes == 0);
    auto record_batch_slice = pending_batch.record_batch->Slice(first_row, slice_rows);

    const auto consumed_budget = std::min(slice_buffer_bytes, pending_batch.remaining_batch_budget);
    pending_batch.remaining_batch_budget -= consumed_budget;
    if (!pending_batch.is_first_batch)
    {
        const auto forgiven_debt =
            std::min(slice_buffer_bytes - consumed_budget, pending_batch.remaining_debt);
        pending_batch.remaining_debt -= forgiven_debt;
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

std::uint64_t RecordBatchSendQueueImpl::available_budget() const noexcept
{
    return available_budget_;
}

} // namespace exasol::udf::v2::internal
