#pragma once

#include <arrow/record_batch.h>

#include <cstdint>

namespace exasol::udf::v2::internal
{

/// Calculates logical value payload bytes for supported scalar values in each row.
/// Throws std::invalid_argument for dictionary, nested, or other unsupported Arrow types.
class RecordBatchRowValueSizeCalculatorInterface
{
public:
    virtual ~RecordBatchRowValueSizeCalculatorInterface() = default;

    RecordBatchRowValueSizeCalculatorInterface(const RecordBatchRowValueSizeCalculatorInterface&) =
        delete;
    RecordBatchRowValueSizeCalculatorInterface& operator=(
        const RecordBatchRowValueSizeCalculatorInterface&) = delete;
    RecordBatchRowValueSizeCalculatorInterface(RecordBatchRowValueSizeCalculatorInterface&&) =
        delete;
    RecordBatchRowValueSizeCalculatorInterface& operator=(
        RecordBatchRowValueSizeCalculatorInterface&&) = delete;

    [[nodiscard]] virtual std::uint64_t calculate_row_value_size_bytes(
        const arrow::RecordBatch& record_batch, std::int64_t row) const = 0;

protected:
    RecordBatchRowValueSizeCalculatorInterface() = default;
};

/// Counts fixed-width value bytes and string payloads with their four-byte
/// length prefixes. Null markers and Arrow metadata are excluded.
/// Throws std::invalid_argument for dictionary, nested, or other unsupported Arrow types.
[[nodiscard]] std::uint64_t calculate_record_batch_row_value_size_bytes(
    const arrow::RecordBatch& record_batch, std::int64_t row);

/// Returns the sum of the logical value payload sizes for a record batch.
[[nodiscard]] std::uint64_t calculate_record_batch_value_size_bytes(
    const arrow::RecordBatch& record_batch);

class ArrowRecordBatchRowValueSizeCalculator final
    : public RecordBatchRowValueSizeCalculatorInterface
{
public:
    [[nodiscard]] std::uint64_t calculate_row_value_size_bytes(
        const arrow::RecordBatch& record_batch, const std::int64_t row) const override
    {
        return calculate_record_batch_row_value_size_bytes(record_batch, row);
    }
};

} // namespace exasol::udf::v2::internal
