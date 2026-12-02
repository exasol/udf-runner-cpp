#include <exasol/udf/v2/internal/record_batch_send_queue_impl.hpp>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace exasol::udf::v2::internal
{
namespace
{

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
        queue.enqueue_batch(batch, end_of_group);
    }

    class RecordBatchSendQueueTest : public testing::Test
    {
    protected:
        void SetUp() override
        {
            queue_ = std::make_unique<RecordBatchSendQueueImpl>(16);
        }

        RecordBatchSendQueueInterface& queue()
        {
            return *queue_;
        }

    private:
        std::unique_ptr<RecordBatchSendQueueInterface> queue_;
    };

} // namespace

TEST_F(RecordBatchSendQueueTest, FirstBatchIsSplitAtConfiguredSizeAndGroupEndStaysOnLastSlice)
{
    enqueue(queue(), make_int64_batch(5), true);

    const auto first = queue().dequeue_slice();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->record_batch->num_rows(), 2);
    EXPECT_FALSE(first->is_end_of_group);

    const auto second = queue().dequeue_slice();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->record_batch->num_rows(), 2);
    EXPECT_FALSE(second->is_end_of_group);

    const auto last = queue().dequeue_slice();
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->record_batch->num_rows(), 1);
    EXPECT_TRUE(last->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, DefaultSliceSizeIsFourMiB)
{
    RecordBatchSendQueueImpl default_queue;
    const auto batch = [&]() {
        arrow::StringBuilder builder;
        EXPECT_TRUE(builder.Append(std::string(4U * 1024U * 1024U, 'x')).ok());
        std::shared_ptr<arrow::Array> array;
        EXPECT_TRUE(builder.Finish(&array).ok());
        return arrow::RecordBatch::Make(arrow::schema({arrow::field("value", arrow::utf8())}), 1,
                                        {std::move(array)});
    }();
    enqueue(default_queue, batch, false);

    const auto slice = default_queue.dequeue_slice();
    ASSERT_TRUE(slice.has_value());
    EXPECT_EQ(slice->record_batch->num_rows(), 1);
    EXPECT_TRUE(default_queue.empty());
}

TEST_F(RecordBatchSendQueueTest, LaterBatchWaitsForCreditAndSendsOnlyCreditedRows)
{
    enqueue(queue(), make_int64_batch(1), false);
    ASSERT_TRUE(queue().dequeue_slice().has_value());

    enqueue(queue(), make_int64_batch(3), true);
    EXPECT_FALSE(queue().dequeue_slice().has_value());

    EXPECT_EQ(queue().add_send_budget(16), 0);
    auto first = queue().dequeue_slice();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->record_batch->num_rows(), 2);
    EXPECT_FALSE(first->is_end_of_group);
    EXPECT_FALSE(queue().dequeue_slice().has_value());

    EXPECT_EQ(queue().add_send_budget(8), 0);
    auto last = queue().dequeue_slice();
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->record_batch->num_rows(), 1);
    EXPECT_TRUE(last->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, ZeroRowBatchCanBeDequeuedWithoutCredit)
{
    enqueue(queue(), make_int64_batch(0), true);
    const auto slice = queue().dequeue_slice();
    ASSERT_TRUE(slice.has_value());
    EXPECT_EQ(slice->record_batch->num_rows(), 0);
    EXPECT_TRUE(slice->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, EnqueueConsumesAvailableBudgetUpToBatchSize)
{
    EXPECT_EQ(queue().add_send_budget(8), 8);
    enqueue(queue(), make_int64_batch(1), false);
    EXPECT_FALSE(queue().empty());
    EXPECT_EQ(queue().available_budget(), 0);
    EXPECT_TRUE(queue().dequeue_slice().has_value());
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, SliceSizesIncludeVariableWidthOffsetsAndValidityBitmap)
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

    const auto first = queue().dequeue_slice();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->record_batch->num_rows(), 2);
    EXPECT_FALSE(first->is_end_of_group);

    const auto second = queue().dequeue_slice();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->record_batch->num_rows(), 2);
    EXPECT_FALSE(second->is_end_of_group);

    const auto last = queue().dequeue_slice();
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->record_batch->num_rows(), 1);
    EXPECT_TRUE(last->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, NestedListCostsUseEachRowsChildValues)
{
    auto values_builder = std::make_shared<arrow::Int64Builder>();
    arrow::ListBuilder builder(arrow::default_memory_pool(), values_builder);
    for (const auto value_count : {0, 0, 4, 0, 0})
    {
        ASSERT_TRUE(builder.Append().ok());
        for (auto value = 0; value < value_count; ++value)
        {
            ASSERT_TRUE(values_builder->Append(value).ok());
        }
    }
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(builder.Finish(&array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("values", arrow::list(arrow::int64()))}), 5,
        {std::move(array)});
    enqueue(queue(), batch, true);

    const auto first = queue().dequeue_slice();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->record_batch->num_rows(), 2);
    EXPECT_FALSE(first->is_end_of_group);

    const auto second = queue().dequeue_slice();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->record_batch->num_rows(), 1);
    EXPECT_FALSE(second->is_end_of_group);

    const auto last = queue().dequeue_slice();
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->record_batch->num_rows(), 2);
    EXPECT_TRUE(last->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, SlicedArrayAccountsForItsFullBackingBuffer)
{
    auto source_batch = make_int64_batch(5);
    const auto batch  = source_batch->Slice(2, 2);
    enqueue(queue(), batch, true);

    const auto first = queue().dequeue_slice();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->record_batch->num_rows(), 1);
    EXPECT_FALSE(first->is_end_of_group);

    const auto last = queue().dequeue_slice();
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->record_batch->num_rows(), 1);
    EXPECT_TRUE(last->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, SlicedArrayChargesItsFirstBitmapByteToTheFirstRow)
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

    const auto first = queue().dequeue_slice();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->record_batch->num_rows(), 1);
    EXPECT_FALSE(first->is_end_of_group);

    const auto last = queue().dequeue_slice();
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->record_batch->num_rows(), 1);
    EXPECT_TRUE(last->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

} // namespace exasol::udf::v2::internal
