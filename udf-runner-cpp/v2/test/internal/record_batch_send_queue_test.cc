#include <exasol/udf/v2/internal/record_batch_row_value_size_calculator.hpp>
#include <exasol/udf/v2/internal/record_batch_send_queue_impl.hpp>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace exasol::udf::v2::internal
{
namespace
{

    class FixedRowValueSizeCalculator final : public RecordBatchRowValueSizeCalculatorInterface
    {
    public:
        explicit FixedRowValueSizeCalculator(std::vector<std::uint64_t> row_sizes)
            : row_sizes_(std::move(row_sizes))
        {
        }

        [[nodiscard]] std::uint64_t calculate_row_value_size_bytes(
            const arrow::RecordBatch& record_batch, const std::int64_t row) const override
        {
            static_cast<void>(record_batch);
            return row_sizes_.at(static_cast<std::size_t>(row));
        }

    private:
        std::vector<std::uint64_t> row_sizes_;
    };

    std::shared_ptr<const arrow::RecordBatch> make_int64_batch(const std::int64_t rows)
    {
        arrow::Int64Builder builder;
        EXPECT_TRUE(
            builder.AppendValues(std::vector<std::int64_t>(static_cast<std::size_t>(rows), 1))
                .ok());
        std::shared_ptr<arrow::Array> array;
        EXPECT_TRUE(builder.Finish(&array).ok());
        return arrow::RecordBatch::Make(arrow::schema({arrow::field("value", arrow::int64())}),
                                        rows, {std::move(array)});
    }

    void enqueue(RecordBatchSendQueueInterface& queue,
                 const std::shared_ptr<const arrow::RecordBatch>& batch,
                 const bool end_of_group)
    {
        const auto record_batch_value_size_bytes = calculate_record_batch_value_size_bytes(*batch);
        queue.enqueue_batch(batch, record_batch_value_size_bytes, end_of_group);
    }

    void expect_slice(RecordBatchSendQueueInterface& queue,
                      const std::int64_t expected_rows,
                      const bool expected_end_of_group)
    {
        const auto slice = queue.dequeue_slice();
        ASSERT_TRUE(slice.has_value());
        EXPECT_EQ(slice->record_batch->num_rows(), expected_rows);
        EXPECT_EQ(slice->is_end_of_group, expected_end_of_group);
    }

    void expect_all_rows_dequeued(RecordBatchSendQueueInterface& queue,
                                  const std::int64_t expected_rows)
    {
        auto rows = std::int64_t{0};
        while (const auto slice = queue.dequeue_slice())
        {
            rows += slice->record_batch->num_rows();
        }
        EXPECT_EQ(rows, expected_rows);
        EXPECT_TRUE(queue.empty());
    }

    class RecordBatchSendQueueTest : public testing::Test
    {
    protected:
        void SetUp() override
        {
            queue_ = std::make_unique<RecordBatchSendQueueImpl>(row_value_size_calculator_, 16);
        }

        RecordBatchSendQueueInterface& queue()
        {
            return *queue_;
        }

    private:
        ArrowRecordBatchRowValueSizeCalculator row_value_size_calculator_;

        std::unique_ptr<RecordBatchSendQueueInterface> queue_;
    };

} // namespace

TEST_F(RecordBatchSendQueueTest, FirstBatchIsSplitAtConfiguredSizeAndGroupEndStaysOnLastSlice)
{
    enqueue(queue(), make_int64_batch(5), true);

    expect_slice(queue(), 2, false);
    expect_slice(queue(), 2, false);
    expect_slice(queue(), 1, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, UsesInjectedRowValueSizesForSlicing)
{
    FixedRowValueSizeCalculator row_value_size_calculator({6, 6});
    RecordBatchSendQueueImpl queue_with_injected_sizer(row_value_size_calculator, 8);
    auto batch = make_int64_batch(2);
    queue_with_injected_sizer.enqueue_batch(batch, 12, true);

    expect_slice(queue_with_injected_sizer, 1, false);
    expect_slice(queue_with_injected_sizer, 1, true);
    EXPECT_TRUE(queue_with_injected_sizer.empty());
}

TEST_F(RecordBatchSendQueueTest, DefaultSliceSizeIsFourMiB)
{
    ArrowRecordBatchRowValueSizeCalculator row_value_size_calculator;
    RecordBatchSendQueueImpl default_queue(row_value_size_calculator);
    const auto batch = [&]() {
        arrow::StringBuilder builder;
        EXPECT_TRUE(builder.Append(std::string(4U * 1024U * 1024U, 'x')).ok());
        std::shared_ptr<arrow::Array> array;
        EXPECT_TRUE(builder.Finish(&array).ok());
        return arrow::RecordBatch::Make(arrow::schema({arrow::field("value", arrow::utf8())}), 1,
                                        {std::move(array)});
    }();
    enqueue(default_queue, batch, false);

    expect_slice(default_queue, 1, false);
    EXPECT_TRUE(default_queue.empty());
}

TEST_F(RecordBatchSendQueueTest, LaterBatchWaitsForCreditAndSendsOnlyCreditedRows)
{
    enqueue(queue(), make_int64_batch(1), false);
    ASSERT_TRUE(queue().dequeue_slice().has_value());

    enqueue(queue(), make_int64_batch(3), true);
    EXPECT_FALSE(queue().dequeue_slice().has_value());

    EXPECT_EQ(queue().add_send_budget(16), 0);
    expect_slice(queue(), 2, false);
    EXPECT_FALSE(queue().dequeue_slice().has_value());

    EXPECT_EQ(queue().add_send_budget(8), 0);
    expect_slice(queue(), 1, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, SharedBudgetPaysDebtAcrossQueuedBatches)
{
    enqueue(queue(), make_int64_batch(1), false);
    ASSERT_TRUE(queue().dequeue_slice().has_value());

    enqueue(queue(), make_int64_batch(3), false);
    enqueue(queue(), make_int64_batch(2), true);
    EXPECT_FALSE(queue().dequeue_slice().has_value());

    EXPECT_EQ(queue().add_send_budget(24), 0);
    expect_slice(queue(), 2, false);
    expect_slice(queue(), 1, false);
    EXPECT_FALSE(queue().dequeue_slice().has_value());

    EXPECT_EQ(queue().add_send_budget(16), 0);
    expect_slice(queue(), 2, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, ZeroRowBatchIsSkippedAndDoesNotConsumeFirstBatchExemption)
{
    const auto empty_batch = make_int64_batch(5)->Slice(0, 0);
    enqueue(queue(), empty_batch, false);

    enqueue(queue(), make_int64_batch(1), true);
    expect_slice(queue(), 1, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, EmptyBatchAfterFirstBatchDoesNotChangeBudgetTracking)
{
    enqueue(queue(), make_int64_batch(1), false);
    enqueue(queue(), make_int64_batch(1)->Slice(0, 0), false);
    enqueue(queue(), make_int64_batch(1), true);

    expect_slice(queue(), 1, false);
    EXPECT_FALSE(queue().dequeue_slice().has_value());
    EXPECT_EQ(queue().add_send_budget(8), 0);
    expect_slice(queue(), 1, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, ZeroSizedRowsCanBeDequeuedWithoutCreditAfterFirstBatch)
{
    enqueue(queue(), make_int64_batch(1), false);
    ASSERT_TRUE(queue().dequeue_slice().has_value());

    arrow::NullBuilder builder;
    ASSERT_TRUE(builder.AppendNull().ok());
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(builder.Finish(&array).ok());
    const auto zero_cost_batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::null())}), 1, {std::move(array)});
    enqueue(queue(), zero_cost_batch, true);

    expect_slice(queue(), 1, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, ZeroSliceSizeLeavesQueuedBatchPending)
{
    ArrowRecordBatchRowValueSizeCalculator row_value_size_calculator;
    RecordBatchSendQueueImpl zero_size_queue(row_value_size_calculator, 0);
    enqueue(zero_size_queue, make_int64_batch(1), true);

    EXPECT_FALSE(zero_size_queue.dequeue_slice().has_value());
    EXPECT_FALSE(zero_size_queue.empty());
}

TEST_F(RecordBatchSendQueueTest, RejectsNullAndNonzeroSizedEmptyBatches)
{
    EXPECT_DEATH(queue().enqueue_batch(nullptr, 0, false), ".*");

    const auto empty_batch = make_int64_batch(1)->Slice(0, 0);
    EXPECT_DEATH(queue().enqueue_batch(empty_batch, 1, false), ".*");
}

TEST_F(RecordBatchSendQueueTest, EnqueueConsumesAvailableBudgetUpToBatchSize)
{
    EXPECT_EQ(queue().add_send_budget(8), 8);
    enqueue(queue(), make_int64_batch(1), false);
    enqueue(queue(), make_int64_batch(1), true);
    expect_slice(queue(), 1, false);
    EXPECT_FALSE(queue().dequeue_slice().has_value());
    EXPECT_EQ(queue().add_send_budget(8), 0);
    expect_slice(queue(), 1, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, SliceSizesIncludeStringValuesAndLengthPrefixes)
{
    arrow::StringBuilder builder;
    ASSERT_TRUE(builder.Append("a").ok());
    ASSERT_TRUE(builder.Append("").ok());
    ASSERT_TRUE(builder.AppendNull().ok());
    ASSERT_TRUE(builder.Append("bcde").ok());
    ASSERT_TRUE(builder.Append("z").ok());
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(builder.Finish(&array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::utf8())}), 5, {std::move(array)});
    enqueue(queue(), batch, true);

    expect_slice(queue(), 3, false);
    expect_slice(queue(), 2, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, SlicedArraySizesOnlyItsVisibleValues)
{
    auto source_batch = make_int64_batch(5);
    const auto batch  = source_batch->Slice(2, 2);
    enqueue(queue(), batch, true);

    expect_slice(queue(), 2, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, NullRowsDoNotChargeValidityBitmapBytes)
{
    arrow::Int64Builder int64_builder;
    arrow::BooleanBuilder boolean_builder;
    for (auto row = 0; row < 16; ++row)
    {
        if (row == 3)
        {
            ASSERT_TRUE(int64_builder.AppendNull().ok());
            ASSERT_TRUE(boolean_builder.AppendNull().ok());
        }
        else
        {
            ASSERT_TRUE(int64_builder.Append(row).ok());
            ASSERT_TRUE(boolean_builder.Append(row % 2 == 0).ok());
        }
    }
    std::shared_ptr<arrow::Array> int64_array;
    std::shared_ptr<arrow::Array> boolean_array;
    ASSERT_TRUE(int64_builder.Finish(&int64_array).ok());
    ASSERT_TRUE(boolean_builder.Finish(&boolean_array).ok());
    auto source_batch =
        arrow::RecordBatch::Make(arrow::schema({arrow::field("int64", arrow::int64()),
                                                arrow::field("boolean", arrow::boolean())}),
                                 16, {std::move(int64_array), std::move(boolean_array)});
    const auto batch = source_batch->Slice(3, 2);
    enqueue(queue(), batch, true);

    expect_slice(queue(), 2, true);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, LargeStringAndDictionaryUseTheirRowCosts)
{
    arrow::LargeStringBuilder large_string_builder;
    ASSERT_TRUE(large_string_builder.Append("a").ok());
    ASSERT_TRUE(large_string_builder.Append("longer").ok());
    ASSERT_TRUE(large_string_builder.AppendNull().ok());
    std::shared_ptr<arrow::Array> large_string_array;
    ASSERT_TRUE(large_string_builder.Finish(&large_string_array).ok());

    arrow::Int8Builder index_builder;
    ASSERT_TRUE(index_builder.AppendValues({0, 1, 0}).ok());
    std::shared_ptr<arrow::Array> indices;
    ASSERT_TRUE(index_builder.Finish(&indices).ok());
    arrow::StringBuilder dictionary_builder;
    ASSERT_TRUE(dictionary_builder.Append("first").ok());
    ASSERT_TRUE(dictionary_builder.Append("second").ok());
    std::shared_ptr<arrow::Array> dictionary;
    ASSERT_TRUE(dictionary_builder.Finish(&dictionary).ok());
    auto dictionary_array = arrow::DictionaryArray::FromArrays(
        arrow::dictionary(arrow::int8(), arrow::utf8()), indices, dictionary);
    ASSERT_TRUE(dictionary_array.ok());

    auto batch = arrow::RecordBatch::Make(
        arrow::schema(
            {arrow::field("large_string", arrow::large_utf8()),
             arrow::field("dictionary", arrow::dictionary(arrow::int8(), arrow::utf8()))}),
        3, {large_string_array, dictionary_array.ValueOrDie()});
    enqueue(queue(), batch, true);

    expect_all_rows_dequeued(queue(), 3);
}

} // namespace exasol::udf::v2::internal
