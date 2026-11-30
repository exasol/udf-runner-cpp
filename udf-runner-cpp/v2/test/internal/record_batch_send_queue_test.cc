#include <exasol/udf/v2/internal/record_batch_send_queue_impl.hpp>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace exasol::udf::v2::internal
{
namespace
{

    arrow::Result<std::shared_ptr<const arrow::RecordBatch>> make_record_batch(
        const std::int64_t num_rows)
    {
        std::vector<std::int64_t> values;
        values.reserve(static_cast<std::size_t>(num_rows));
        for (std::int64_t row = 0; row < num_rows; ++row)
        {
            values.push_back(row);
        }

        arrow::Int64Builder builder;
        ARROW_RETURN_NOT_OK(builder.AppendValues(values));
        std::shared_ptr<arrow::Array> values_array;
        ARROW_RETURN_NOT_OK(builder.Finish(&values_array));

        auto schema = arrow::schema({arrow::field("value", arrow::int64())});
        return arrow::RecordBatch::Make(std::move(schema), num_rows, {std::move(values_array)});
    }

    std::uint64_t array_buffer_bytes(const arrow::ArrayData& array_data)
    {
        std::uint64_t result = 0;
        for (const auto& buffer : array_data.buffers)
        {
            if (buffer)
            {
                result += static_cast<std::uint64_t>(buffer->size());
            }
        }
        for (const auto& child_data : array_data.child_data)
        {
            result += array_buffer_bytes(*child_data);
        }
        return result;
    }

    std::uint64_t serialized_buffer_bytes(const arrow::RecordBatch& batch)
    {
        std::uint64_t result = 0;
        for (const auto& column : batch.columns())
        {
            result += array_buffer_bytes(*column->data());
        }
        return result;
    }

    arrow::Status enqueue_batch(RecordBatchSendQueueInterface& queue,
                                const std::shared_ptr<const arrow::RecordBatch>& batch,
                                const bool is_end_of_group,
                                const std::uint64_t consumed_budget_bytes = 0)
    {
        return queue.enqueue_batch(batch, serialized_buffer_bytes(*batch), consumed_budget_bytes,
                                   is_end_of_group);
    }

    class RecordBatchSendQueueTest : public testing::Test
    {
    protected:
        void SetUp() override
        {
            queue_ = std::make_unique<RecordBatchSendQueueImpl>();
        }

        std::shared_ptr<const arrow::RecordBatch> make_batch(const std::int64_t num_rows)
        {
            auto result = make_record_batch(num_rows);
            if (!result.ok())
            {
                ADD_FAILURE() << result.status();
                return nullptr;
            }
            return std::move(result).ValueOrDie();
        }

        void enqueue_and_dequeue_first_batch()
        {
            const auto batch = make_batch(1);
            ASSERT_NE(batch, nullptr);
            ASSERT_TRUE(enqueue_batch(queue(), batch, false).ok());
            ASSERT_TRUE(queue().dequeue_batch().has_value());
        }

        RecordBatchSendQueueInterface& queue()
        {
            return *queue_;
        }

    private:
        std::unique_ptr<RecordBatchSendQueueInterface> queue_;
    };

} // namespace

TEST_F(RecordBatchSendQueueTest, FirstBatchIsDequeuedWithoutCredit)
{
    const auto batch = make_batch(3);
    ASSERT_NE(batch, nullptr);
    const auto batch_bytes = serialized_buffer_bytes(*batch);

    EXPECT_EQ(queue().add_send_budget(2), 2);
    ASSERT_TRUE(enqueue_batch(queue(), batch, true).ok());
    auto queued_batch = queue().dequeue_batch();

    ASSERT_TRUE(queued_batch.has_value());
    EXPECT_EQ(queued_batch->record_batch, batch);
    EXPECT_EQ(queued_batch->record_batch->num_rows(), 3);
    EXPECT_EQ(queued_batch->buffer_bytes, batch_bytes);
    EXPECT_TRUE(queued_batch->is_end_of_group);
    EXPECT_TRUE(queue().empty());
    EXPECT_EQ(queue().available_budget(), 2);
}

TEST_F(RecordBatchSendQueueTest, LaterBatchWaitsUntilItsDebtIsPaid)
{
    enqueue_and_dequeue_first_batch();

    EXPECT_EQ(queue().add_send_budget(5), 5);

    const auto batch = make_batch(3);
    ASSERT_NE(batch, nullptr);
    const auto batch_bytes = serialized_buffer_bytes(*batch);
    ASSERT_GT(batch_bytes, 5);
    const auto debt = batch_bytes - 5;
    ASSERT_TRUE(enqueue_batch(queue(), batch, true, 5).ok());
    EXPECT_EQ(queue().available_budget(), 0);
    EXPECT_FALSE(queue().dequeue_batch().has_value());

    EXPECT_EQ(queue().add_send_budget(static_cast<std::uint32_t>(debt - 1)), 0);
    EXPECT_FALSE(queue().dequeue_batch().has_value());
    EXPECT_EQ(queue().available_budget(), 0);

    EXPECT_EQ(queue().add_send_budget(2), 1);
    auto queued_batch = queue().dequeue_batch();
    ASSERT_TRUE(queued_batch.has_value());
    EXPECT_EQ(queued_batch->record_batch, batch);
    EXPECT_EQ(queued_batch->record_batch->num_rows(), 3);
    EXPECT_EQ(queued_batch->buffer_bytes, batch_bytes);
    EXPECT_TRUE(queued_batch->is_end_of_group);
    EXPECT_TRUE(queue().empty());
    EXPECT_EQ(queue().available_budget(), 1);
}

TEST_F(RecordBatchSendQueueTest, ZeroByteBatchCanBeDequeuedWithoutCredit)
{
    enqueue_and_dequeue_first_batch();

    const auto empty_batch = make_batch(0);
    ASSERT_NE(empty_batch, nullptr);
    ASSERT_TRUE(enqueue_batch(queue(), empty_batch, true).ok());

    auto queued_batch = queue().dequeue_batch();
    ASSERT_TRUE(queued_batch.has_value());
    EXPECT_EQ(queued_batch->record_batch, empty_batch);
    EXPECT_EQ(queued_batch->record_batch->num_rows(), 0);
    EXPECT_EQ(queued_batch->buffer_bytes, 0);
    EXPECT_TRUE(queued_batch->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, RejectsNullBatchWithoutChangingQueueState)
{
    const auto status = queue().enqueue_batch(nullptr, 0, 0, false);

    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(queue().empty());
    EXPECT_EQ(queue().available_budget(), 0);
}

TEST_F(RecordBatchSendQueueTest, RejectsBudgetConsumptionLargerThanBatch)
{
    const auto batch = make_batch(1);
    ASSERT_NE(batch, nullptr);

    const auto batch_size = serialized_buffer_bytes(*batch);
    const auto status     = queue().enqueue_batch(batch, batch_size, batch_size + 1, false);

    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(queue().empty());
    EXPECT_EQ(queue().available_budget(), 0);
    EXPECT_EQ(batch.use_count(), 1);
}

TEST_F(RecordBatchSendQueueTest, AccumulatesSendBudget)
{
    EXPECT_EQ(queue().add_send_budget(10), 10);
    EXPECT_EQ(queue().add_send_budget(20), 20);

    EXPECT_EQ(queue().available_budget(), 30);
}

TEST_F(RecordBatchSendQueueTest, PeerCreditPaysBatchDebtBeforeBecomingContextBudget)
{
    enqueue_and_dequeue_first_batch();

    EXPECT_EQ(queue().add_send_budget(5), 5);

    const auto batch = make_batch(3);
    ASSERT_NE(batch, nullptr);
    const auto batch_bytes = serialized_buffer_bytes(*batch);
    ASSERT_GT(batch_bytes, 5);
    const auto debt = batch_bytes - 5;
    ASSERT_TRUE(enqueue_batch(queue(), batch, true, 5).ok());
    EXPECT_EQ(queue().available_budget(), 0);

    EXPECT_EQ(queue().add_send_budget(static_cast<std::uint32_t>(debt - 1)), 0);
    EXPECT_FALSE(queue().dequeue_batch().has_value());
    EXPECT_EQ(queue().add_send_budget(1), 0);

    auto queued_batch = queue().dequeue_batch();
    ASSERT_TRUE(queued_batch.has_value());
    EXPECT_EQ(queued_batch->buffer_bytes, batch_bytes);
    EXPECT_TRUE(queued_batch->is_end_of_group);
    EXPECT_TRUE(queue().empty());
}

TEST_F(RecordBatchSendQueueTest, ReturnsOnlyCreditThatRemainsAfterBatchDebt)
{
    enqueue_and_dequeue_first_batch();

    EXPECT_EQ(queue().add_send_budget(10), 10);

    const auto batch = make_batch(2);
    ASSERT_NE(batch, nullptr);
    const auto batch_bytes           = serialized_buffer_bytes(*batch);
    const auto consumed_budget_bytes = std::uint64_t{10};
    ASSERT_GT(batch_bytes, consumed_budget_bytes);
    const auto debt = batch_bytes - consumed_budget_bytes;
    ASSERT_GT(debt, 3);
    ASSERT_TRUE(enqueue_batch(queue(), batch, true, consumed_budget_bytes).ok());
    EXPECT_EQ(queue().available_budget(), 0);

    EXPECT_EQ(queue().add_send_budget(static_cast<std::uint32_t>(debt - 3)), 0);
    EXPECT_EQ(queue().add_send_budget(5), 2);
    EXPECT_EQ(queue().available_budget(), 2);
    EXPECT_TRUE(queue().dequeue_batch().has_value());
}

TEST_F(RecordBatchSendQueueTest, RejectsBudgetConsumptionNotPreviouslyGranted)
{
    const auto batch = make_batch(1);
    ASSERT_NE(batch, nullptr);

    const auto status = enqueue_batch(queue(), batch, false, 1);

    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(queue().empty());
    EXPECT_EQ(queue().available_budget(), 0);
    EXPECT_EQ(batch.use_count(), 1);
}

} // namespace exasol::udf::v2::internal
