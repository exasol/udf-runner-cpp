#include <exasol/udf/v2/internal/record_batch_size_calculator.hpp>

#include <exasol/udf/v2/assert.hpp>

#include <arrow/array.h>
#include <arrow/array/array_binary.h>

#include <cstdint>
#include <stdexcept>
#include <string>

namespace exasol::udf::v2::internal
{
namespace
{

    std::uint64_t row_value_size_bytes(const arrow::Array& array, std::int64_t row);

    [[noreturn]] void throw_unsupported_type(const arrow::Array& array)
    {
        throw std::invalid_argument("unsupported Arrow type for value size calculation: " +
                                    array.type()->ToString());
    }

    template <typename BinaryArray>
    const BinaryArray& binary_array(const arrow::Array& array)
    {
        // Arrow arrays may originate from user-provided C data, so verify the concrete class
        // before calling its typed value accessors instead of relying only on type_id().
        if (const auto* typed_array = dynamic_cast<const BinaryArray*>(&array))
        {
            return *typed_array;
        }
        throw_unsupported_type(array);
    }

    template <typename BinaryArray>
    std::uint64_t row_binary_value_size_bytes(const arrow::Array& array, const std::int64_t row)
    {
        return sizeof(std::int32_t) +
               static_cast<std::uint64_t>(binary_array<BinaryArray>(array).value_length(row));
    }

    template <typename BinaryArray>
    std::uint64_t batch_binary_value_size_bytes(const BinaryArray& array)
    {
        const auto null_count      = array.null_count();
        const auto non_null_values = static_cast<std::uint64_t>(array.length() - null_count);
        auto value_bytes           = static_cast<std::uint64_t>(array.total_values_length());
        if (null_count > 0)
        {
            for (auto row = std::int64_t{0}; row < array.length(); ++row)
            {
                if (array.IsNull(row))
                {
                    value_bytes -= static_cast<std::uint64_t>(array.value_length(row));
                }
            }
        }
        return value_bytes + non_null_values * sizeof(std::int32_t);
    }

    std::uint64_t row_value_size_bytes(const arrow::Array& array, const std::int64_t row)
    {
        const auto type_id = array.type_id();
        if (type_id == arrow::Type::NA)
        {
            return 0;
        }
        if (type_id == arrow::Type::DICTIONARY)
        {
            throw_unsupported_type(array);
        }

        const auto width = array.type()->byte_width();
        if (width > 0)
        {
            return array.IsNull(row) ? 0 : static_cast<std::uint64_t>(width);
        }

        switch (type_id)
        {
            case arrow::Type::BOOL:
                return array.IsNull(row) ? 0 : 1;
            case arrow::Type::STRING:
                return array.IsNull(row)
                           ? 0
                           : row_binary_value_size_bytes<arrow::StringArray>(array, row);
            case arrow::Type::BINARY:
                return array.IsNull(row)
                           ? 0
                           : row_binary_value_size_bytes<arrow::BinaryArray>(array, row);
            case arrow::Type::LARGE_STRING:
                return array.IsNull(row)
                           ? 0
                           : row_binary_value_size_bytes<arrow::LargeStringArray>(array, row);
            case arrow::Type::LARGE_BINARY:
                return array.IsNull(row)
                           ? 0
                           : row_binary_value_size_bytes<arrow::LargeBinaryArray>(array, row);
            default:
                throw_unsupported_type(array);
        }
    }

} // namespace

std::uint64_t ArrowRecordBatchSizeCalculator::calculate_row_value_size_bytes(
    const arrow::RecordBatch& record_batch, const std::int64_t row) const
{
    EXASOL_UDF_ASSERT(row >= 0 && row < record_batch.num_rows());
    auto total = std::uint64_t{0};
    for (const auto& column : record_batch.columns())
    {
        total += row_value_size_bytes(*column, row);
    }
    return total;
}

std::uint64_t ArrowRecordBatchSizeCalculator::calculate_batch_value_size_bytes(
    const arrow::RecordBatch& record_batch) const
{
    auto total = std::uint64_t{0};
    for (const auto& column : record_batch.columns())
    {
        const auto& array = *column;
        const auto non_null_values =
            static_cast<std::uint64_t>(array.length() - array.null_count());
        const auto type_id = array.type_id();
        if (type_id == arrow::Type::NA)
        {
            continue;
        }
        if (type_id == arrow::Type::DICTIONARY)
        {
            throw_unsupported_type(array);
        }

        const auto width = array.type()->byte_width();
        if (width > 0)
        {
            total += non_null_values * static_cast<std::uint64_t>(width);
            continue;
        }

        switch (array.type_id())
        {
            case arrow::Type::BOOL:
                total += non_null_values;
                break;
            case arrow::Type::STRING:
                total += batch_binary_value_size_bytes(binary_array<arrow::StringArray>(array));
                break;
            case arrow::Type::BINARY:
                total += batch_binary_value_size_bytes(binary_array<arrow::BinaryArray>(array));
                break;
            case arrow::Type::LARGE_STRING:
                total +=
                    batch_binary_value_size_bytes(binary_array<arrow::LargeStringArray>(array));
                break;
            case arrow::Type::LARGE_BINARY:
                total +=
                    batch_binary_value_size_bytes(binary_array<arrow::LargeBinaryArray>(array));
                break;
            default:
                throw_unsupported_type(array);
        }
    }
    return total;
}

} // namespace exasol::udf::v2::internal
