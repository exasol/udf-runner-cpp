#include <exasol/udf/v2/internal/record_batch_send_queue_impl.hpp>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <numeric>
#include <vector>

namespace exasol::udf::v2::internal
{
namespace
{

    std::shared_ptr<const arrow::RecordBatch> make_batch(const std::int64_t rows)
    {
        std::vector<std::int64_t> values(static_cast<std::size_t>(rows));
        std::iota(values.begin(), values.end(), 0);
        arrow::Int64Builder builder;
        EXPECT_TRUE(builder.AppendValues(values).ok());
        std::shared_ptr<arrow::Array> array;
        EXPECT_TRUE(builder.Finish(&array).ok());
        return arrow::RecordBatch::Make(arrow::schema({arrow::field("value", arrow::int64())}),
                                        rows, {std::move(array)});
    }

    void enqueue(RecordBatchSendQueueInterface& queue,
                 const std::shared_ptr<const arrow::RecordBatch>& batch,
                 const std::vector<std::uint64_t>& row_bytes,
                 const bool end_of_group,
                 const std::uint64_t consumed_budget = 0)
    {
        const auto batch_bytes =
            std::accumulate(row_bytes.begin(), row_bytes.end(), std::uint64_t{0});
        queue.enqueue_batch(batch, batch_bytes, consumed_budget, row_bytes, end_of_group);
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
    const auto batch = make_batch(5);
    enqueue(queue(), batch, {8, 8, 8, 8, 8}, true);

    const auto first = queue().dequeue_slice();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->record_batch->num_rows(), 2);
    EXPECT_EQ(first->buffer_bytes, 16);
    EXPECT_FALSE(first->is_end_of_group);

    const auto second = queue().dequeue_slice();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->record_batch->num_rows(), 2);
    EXPECT_EQ(second->buffer_bytes, 16);
    EXPECT_FALSE(second->is_end_of_group);

    const auto last = queue().dequeue_slice();
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->record_batch->num_rows(), 1);
    EXPECT_EQ(last->buffer_bytes, 8);
    EXPECT_TRUE(last->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, DefaultSliceSizeIsFourMiB)
{
    RecordBatchSendQueueImpl default_queue;
    const auto batch = make_batch(2);
    enqueue(default_queue, batch, {2U * 1024U * 1024U, 2U * 1024U * 1024U}, false);

    const auto slice = default_queue.dequeue_slice();
    ASSERT_TRUE(slice.has_value());
    EXPECT_EQ(slice->record_batch->num_rows(), 2);
    EXPECT_EQ(slice->buffer_bytes, 4U * 1024U * 1024U);
    EXPECT_TRUE(default_queue.empty());
}

TEST_F(RecordBatchSendQueueTest, LaterBatchWaitsForCreditAndSendsOnlyCreditedRows)
{
    enqueue(queue(), make_batch(1), {1}, false);
    ASSERT_TRUE(queue().dequeue_slice().has_value());

    const auto batch = make_batch(3);
    enqueue(queue(), batch, {8, 8, 8}, true);
    EXPECT_FALSE(queue().dequeue_slice().has_value());

    EXPECT_EQ(queue().add_send_budget(16), 0);
    auto first = queue().dequeue_slice();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->record_batch->num_rows(), 2);
    EXPECT_EQ(first->buffer_bytes, 16);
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
    enqueue(queue(), make_batch(0), {}, true);
    const auto slice = queue().dequeue_slice();
    ASSERT_TRUE(slice.has_value());
    EXPECT_EQ(slice->record_batch->num_rows(), 0);
    EXPECT_TRUE(slice->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, EnqueueConsumesTheReportedContextBudget)
{
    const auto batch = make_batch(1);
    EXPECT_EQ(queue().add_send_budget(8), 8);
    enqueue(queue(), batch, {8}, false, 8);
    EXPECT_FALSE(queue().empty());
    EXPECT_EQ(queue().available_budget(), 0);
    EXPECT_TRUE(queue().dequeue_slice().has_value());
    EXPECT_TRUE(queue().empty());
}

} // namespace exasol::udf::v2::internal
