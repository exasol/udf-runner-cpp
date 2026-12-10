#pragma once

#include <arrow/record_batch.h>

#include <cstdint>

namespace exasol::udf::v2::internal
{

/// Calculates logical value payload bytes per row and per record batch.
/// The batch result must equal the sum of its row results; implementations may
/// use a more efficient batch strategy.
/// Throws std::invalid_argument for dictionary, nested, or other unsupported Arrow types.
class RecordBatchSizeCalculatorInterface
{
public:
    virtual ~RecordBatchSizeCalculatorInterface() = default;

    RecordBatchSizeCalculatorInterface(const RecordBatchSizeCalculatorInterface&) = delete;
    RecordBatchSizeCalculatorInterface& operator=(const RecordBatchSizeCalculatorInterface&) =
        delete;
    RecordBatchSizeCalculatorInterface(RecordBatchSizeCalculatorInterface&&)            = delete;
    RecordBatchSizeCalculatorInterface& operator=(RecordBatchSizeCalculatorInterface&&) = delete;

    [[nodiscard]] virtual std::uint64_t calculate_row_value_size_bytes(
        const arrow::RecordBatch& record_batch, std::int64_t row) const = 0;
    [[nodiscard]] virtual std::uint64_t calculate_batch_value_size_bytes(
        const arrow::RecordBatch& record_batch) const = 0;

protected:
    RecordBatchSizeCalculatorInterface() = default;
};

/// Counts fixed-width value bytes and string payloads with their four-byte
/// length prefixes. Null markers and Arrow metadata are excluded.
/// Throws std::invalid_argument for dictionary, nested, or other unsupported Arrow types.
[[nodiscard]] std::uint64_t calculate_record_batch_row_value_size_bytes(
    const arrow::RecordBatch& record_batch, std::int64_t row);

/// Returns the sum of the logical value payload sizes for a record batch.
[[nodiscard]] std::uint64_t calculate_record_batch_value_size_bytes(
    const arrow::RecordBatch& record_batch);

class ArrowRecordBatchSizeCalculator final : public RecordBatchSizeCalculatorInterface
{
public:
    [[nodiscard]] std::uint64_t calculate_row_value_size_bytes(
        const arrow::RecordBatch& record_batch, const std::int64_t row) const override
    {
        return calculate_record_batch_row_value_size_bytes(record_batch, row);
    }

    [[nodiscard]] std::uint64_t calculate_batch_value_size_bytes(
        const arrow::RecordBatch& record_batch) const override
    {
        return calculate_record_batch_value_size_bytes(record_batch);
    }
};

} // namespace exasol::udf::v2::internal
