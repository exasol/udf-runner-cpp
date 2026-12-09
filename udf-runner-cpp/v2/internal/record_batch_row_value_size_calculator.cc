#include <exasol/udf/v2/internal/record_batch_row_value_size_calculator.hpp>

#include <exasol/udf/v2/assert.hpp>

#include <arrow/array.h>
#include <arrow/array/data.h>
#include <arrow/array/array_dict.h>

#include <cstddef>
#include <utility>

namespace exasol::udf::v2::internal
{
namespace
{

    std::uint64_t row_value_size_bytes(const arrow::Array& array, std::int64_t row);

    template <typename Offset>
    std::pair<std::int64_t, std::int64_t> value_range(const arrow::Array& array,
                                                      const std::int64_t row) noexcept
    {
        const auto* offsets = array.data()->buffers[1]->data_as<Offset>();
        const auto index    = array.offset() + row;
        return {static_cast<std::int64_t>(offsets[index]),
                static_cast<std::int64_t>(offsets[index + 1])};
    }

    std::int64_t get_dictionary_index(const arrow::Array& array, const std::int64_t row) noexcept
    {
        const auto dictionary_array = arrow::DictionaryArray(array.data());
        return dictionary_array.GetValueIndex(row);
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
            case arrow::Type::BOOL:
                return 1;
            case arrow::Type::STRING:
            case arrow::Type::BINARY:
            case arrow::Type::LARGE_STRING:
            case arrow::Type::LARGE_BINARY:
            {
                const auto range = type_id == arrow::Type::STRING || type_id == arrow::Type::BINARY
                                       ? value_range<std::int32_t>(array, row)
                                       : value_range<std::int64_t>(array, row);
                const auto value_size = static_cast<std::uint64_t>(range.second - range.first);
                // ZMQ includes the four-byte string length prefix in its budget.
                return sizeof(std::int32_t) + value_size;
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
