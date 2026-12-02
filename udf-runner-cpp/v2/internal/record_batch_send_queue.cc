#include <exasol/udf/v2/internal/record_batch_send_queue_impl.hpp>

#include <exasol/udf/v2/assert.hpp>

#include <arrow/array.h>
#include <arrow/array/data.h>

#include <algorithm>
#include <limits>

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

    std::uint64_t row_buffer_bytes(const arrow::Array& array, std::int64_t row);

    std::uint64_t bitmap_buffer_bytes(const arrow::Array& array,
                                      const std::int64_t row,
                                      const bool has_value_bitmap)
    {
        const auto bit_index = array.offset() + row;
        if (row != 0 && bit_index % 8 != 0)
        {
            return 0;
        }
        return static_cast<std::uint64_t>(has_value_bitmap) +
               static_cast<std::uint64_t>(array.null_count() > 0);
    }

    std::int64_t offset_width(const arrow::Type::type type_id)
    {
        switch (type_id)
        {
            case arrow::Type::BINARY:
            case arrow::Type::STRING:
            case arrow::Type::LIST:
            case arrow::Type::MAP:
                return 4;
            case arrow::Type::LARGE_BINARY:
            case arrow::Type::LARGE_STRING:
            case arrow::Type::LARGE_LIST:
                return 8;
            default:
                return 0;
        }
    }

    struct OffsetRange
    {
        std::int64_t begin;
        std::int64_t end;
    };

    template <typename Offset>
    OffsetRange offset_range(const arrow::Array& array, const std::int64_t row)
    {
        const auto* offsets = array.data()->buffers[1]->data_as<Offset>();
        const auto index    = array.offset() + row;
        return {.begin = static_cast<std::int64_t>(offsets[index]),
                .end   = static_cast<std::int64_t>(offsets[index + 1])};
    }

    std::uint64_t offset_buffer_bytes(const arrow::Array& array,
                                      const std::int64_t row,
                                      const std::int64_t width)
    {
        const auto first_offset = array.offset() + row == 0;
        return static_cast<std::uint64_t>(width) * (1U + static_cast<std::uint64_t>(first_offset));
    }

    std::uint64_t nested_child_row_bytes(const std::shared_ptr<arrow::Array>& child)
    {
        auto total = std::uint64_t{0};
        for (auto row = std::int64_t{0}; row < child->length(); ++row)
        {
            total += row_buffer_bytes(*child, row);
        }
        return total;
    }

    std::uint64_t struct_row_buffer_bytes(const arrow::Array& array, const std::int64_t row)
    {
        auto total = bitmap_buffer_bytes(array, row, false);
        for (const auto& child_data : array.data()->child_data)
        {
            const auto child = arrow::MakeArray(child_data)->Slice(array.offset() + row, 1);
            total += nested_child_row_bytes(child);
        }
        return total;
    }

    std::uint64_t fixed_size_list_row_buffer_bytes(const arrow::Array& array,
                                                   const std::int64_t row)
    {
        const auto fixed_list_type =
            std::static_pointer_cast<arrow::FixedSizeListType>(array.type());
        const auto list_size   = static_cast<std::int64_t>(fixed_list_type->list_size());
        const auto child_start = (array.offset() + row) * list_size;
        const auto child =
            arrow::MakeArray(array.data()->child_data[0])->Slice(child_start, list_size);
        return bitmap_buffer_bytes(array, row, false) + nested_child_row_bytes(child);
    }

    std::uint64_t list_row_buffer_bytes(const arrow::Array& array,
                                        const std::int64_t row,
                                        const std::int64_t width)
    {
        const auto range = width == 4 ? offset_range<std::int32_t>(array, row)
                                      : offset_range<std::int64_t>(array, row);
        const auto child = arrow::MakeArray(array.data()->child_data[0])
                               ->Slice(range.begin, range.end - range.begin);
        return offset_buffer_bytes(array, row, width) + bitmap_buffer_bytes(array, row, false) +
               nested_child_row_bytes(child);
    }

    std::uint64_t binary_row_buffer_bytes(const arrow::Array& array,
                                          const std::int64_t row,
                                          const std::int64_t width)
    {
        const auto range       = width == 4 ? offset_range<std::int32_t>(array, row)
                                            : offset_range<std::int64_t>(array, row);
        const auto value_bytes = static_cast<std::uint64_t>(range.end - range.begin);
        return offset_buffer_bytes(array, row, width) + value_bytes +
               bitmap_buffer_bytes(array, row, false);
    }

    std::uint64_t fallback_row_buffer_bytes(const arrow::Array& array, const std::int64_t row)
    {
        // Which other Arrow types does the runner support? Add type-specific sizing
        // before relying on precise per-row budgets; this is an even-share estimate.
        const auto buffer_bytes = array_buffer_bytes(*array.data());
        const auto rows         = static_cast<std::uint64_t>(array.length());
        const auto row_index    = static_cast<std::uint64_t>(row);
        return buffer_bytes / rows + static_cast<std::uint64_t>(row_index < buffer_bytes % rows);
    }

    std::uint64_t row_buffer_bytes(const arrow::Array& array, const std::int64_t row)
    {
        const auto type_id = array.type_id();
        const auto width   = array.type()->byte_width();
        if (width > 0)
        {
            return static_cast<std::uint64_t>(width) + bitmap_buffer_bytes(array, row, false);
        }

        if (type_id == arrow::Type::BOOL)
        {
            return bitmap_buffer_bytes(array, row, true);
        }

        if (type_id == arrow::Type::STRUCT)
        {
            return struct_row_buffer_bytes(array, row);
        }
        if (type_id == arrow::Type::FIXED_SIZE_LIST)
        {
            return fixed_size_list_row_buffer_bytes(array, row);
        }

        const auto width_for_offsets = offset_width(type_id);
        if (width_for_offsets == 0)
        {
            return fallback_row_buffer_bytes(array, row);
        }
        if (type_id == arrow::Type::LIST || type_id == arrow::Type::LARGE_LIST ||
            type_id == arrow::Type::MAP)
        {
            return list_row_buffer_bytes(array, row, width_for_offsets);
        }
        return binary_row_buffer_bytes(array, row, width_for_offsets);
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
