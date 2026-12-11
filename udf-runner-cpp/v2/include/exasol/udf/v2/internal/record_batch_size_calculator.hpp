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

class ArrowRecordBatchSizeCalculator final : public RecordBatchSizeCalculatorInterface
{
public:
    [[nodiscard]] std::uint64_t calculate_row_value_size_bytes(
        const arrow::RecordBatch& record_batch, std::int64_t row) const override;

    [[nodiscard]] std::uint64_t calculate_batch_value_size_bytes(
        const arrow::RecordBatch& record_batch) const override;
};

} // namespace exasol::udf::v2::internal
