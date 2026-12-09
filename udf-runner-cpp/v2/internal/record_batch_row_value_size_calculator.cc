#include <exasol/udf/v2/internal/record_batch_row_value_size_calculator.hpp>

#include <exasol/udf/v2/assert.hpp>

#include <arrow/array.h>
#include <arrow/array/data.h>
#include <arrow/array/array_dict.h>

#include <cstddef>
#include <limits>
#include <utility>

namespace exasol::udf::v2::internal
{
namespace
{

    std::uint64_t row_value_size_bytes(const arrow::Array& array, std::int64_t row);

    template <typename Offset>
    std::pair<std::int64_t, std::int64_t> list_range(const arrow::Array& array,
                                                     const std::int64_t row)
    {
        const auto* offsets = array.data()->buffers[1]->data_as<Offset>();
        const auto index    = array.offset() + row;
        return {static_cast<std::int64_t>(offsets[index]),
                static_cast<std::int64_t>(offsets[index + 1])};
    }

    template <typename Index>
    std::int64_t dictionary_index(const arrow::Array& array, const std::int64_t row)
    {
        const auto* indices = array.data()->buffers[1]->data_as<Index>();
        return static_cast<std::int64_t>(indices[array.offset() + row]);
    }

    std::int64_t get_dictionary_index(const arrow::Array& array, const std::int64_t row)
    {
        const auto dictionary_type = std::static_pointer_cast<arrow::DictionaryType>(array.type());
        switch (dictionary_type->index_type()->id())
        {
            case arrow::Type::INT8:
                return dictionary_index<std::int8_t>(array, row);
            case arrow::Type::UINT8:
                return dictionary_index<std::uint8_t>(array, row);
            case arrow::Type::INT16:
                return dictionary_index<std::int16_t>(array, row);
            case arrow::Type::UINT16:
                return dictionary_index<std::uint16_t>(array, row);
            case arrow::Type::INT32:
                return dictionary_index<std::int32_t>(array, row);
            case arrow::Type::UINT32:
                return dictionary_index<std::uint32_t>(array, row);
            case arrow::Type::INT64:
                return dictionary_index<std::int64_t>(array, row);
            case arrow::Type::UINT64:
            {
                const auto* indices = array.data()->buffers[1]->data_as<std::uint64_t>();
                const auto index    = indices[array.offset() + row];
                EXASOL_UDF_ASSERT(
                    index <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));
                return static_cast<std::int64_t>(index);
            }
            default:
                EXASOL_UDF_ASSERT(false);
                return 0;
        }
    }

    std::uint64_t nested_array_value_size_bytes(const std::shared_ptr<arrow::Array>& array)
    {
        auto total = std::uint64_t{0};
        for (auto row = std::int64_t{0}; row < array->length(); ++row)
        {
            total += row_value_size_bytes(*array, row);
        }
        return total;
    }

    std::uint64_t row_value_size_bytes(const arrow::Array& array, const std::int64_t row)
    {
        if (array.IsNull(row))
        {
            return 0;
        }

        const auto type_id = array.type_id();
        if (type_id == arrow::Type::DICTIONARY)
        {
            const auto index      = get_dictionary_index(array, row);
            const auto dictionary = arrow::MakeArray(array.data()->dictionary);
            return row_value_size_bytes(*dictionary, index);
        }

        const auto width = array.type()->byte_width();
        if (width > 0)
        {
            return static_cast<std::uint64_t>(width);
        }

        switch (type_id)
        {
            case arrow::Type::NA:
                return 0;
            case arrow::Type::BOOL:
                return 1;
            case arrow::Type::STRING:
            case arrow::Type::BINARY:
            case arrow::Type::LARGE_STRING:
            case arrow::Type::LARGE_BINARY:
            {
                const auto range = type_id == arrow::Type::STRING || type_id == arrow::Type::BINARY
                                       ? list_range<std::int32_t>(array, row)
                                       : list_range<std::int64_t>(array, row);
                const auto value_size = static_cast<std::uint64_t>(range.second - range.first);
                // ZMQ includes the four-byte string length prefix in its budget.
                return sizeof(std::int32_t) + value_size;
            }
            case arrow::Type::STRUCT:
            {
                auto total = std::uint64_t{0};
                for (const auto& child_data : array.data()->child_data)
                {
                    const auto child = arrow::MakeArray(child_data)->Slice(array.offset() + row, 1);
                    total += nested_array_value_size_bytes(child);
                }
                return total;
            }
            case arrow::Type::FIXED_SIZE_LIST:
            {
                const auto fixed_list_type =
                    std::static_pointer_cast<arrow::FixedSizeListType>(array.type());
                const auto list_size   = static_cast<std::int64_t>(fixed_list_type->list_size());
                const auto child_start = (array.offset() + row) * list_size;
                const auto child =
                    arrow::MakeArray(array.data()->child_data[0])->Slice(child_start, list_size);
                return nested_array_value_size_bytes(child);
            }
            case arrow::Type::LIST:
            case arrow::Type::MAP:
            case arrow::Type::LARGE_LIST:
            {
                const auto range = type_id == arrow::Type::LARGE_LIST
                                       ? list_range<std::int64_t>(array, row)
                                       : list_range<std::int32_t>(array, row);
                const auto child = arrow::MakeArray(array.data()->child_data[0])
                                       ->Slice(range.first, range.second - range.first);
                return nested_array_value_size_bytes(child);
            }
            default:
                EXASOL_UDF_ASSERT(false);
                return 0;
        }
    }

} // namespace

std::uint64_t calculate_record_batch_row_value_size_bytes(const arrow::RecordBatch& record_batch,
                                                          const std::int64_t row)
{
    EXASOL_UDF_ASSERT(row >= 0 && row < record_batch.num_rows());
    auto total = std::uint64_t{0};
    for (const auto& column : record_batch.columns())
    {
        total += row_value_size_bytes(*column, row);
    }
    return total;
}

std::uint64_t calculate_record_batch_value_size_bytes(const arrow::RecordBatch& record_batch)
{
    auto total = std::uint64_t{0};
    for (auto row = std::int64_t{0}; row < record_batch.num_rows(); ++row)
    {
        total += calculate_record_batch_row_value_size_bytes(record_batch, row);
    }
    return total;
}

} // namespace exasol::udf::v2::internal
