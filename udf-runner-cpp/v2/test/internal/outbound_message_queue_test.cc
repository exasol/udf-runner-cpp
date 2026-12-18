#include <exasol/udf/v2/internal/outbound_message_queue.hpp>

#include <gtest/gtest.h>

#include "../common/interface_mocks.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

using namespace exasol::udf::v2;
using namespace exasol::udf::v2::internal;

class BoundedQueue
{
public:
    explicit BoundedQueue(const std::size_t capacity) : capacity_(capacity)
    {
    }

    bool enqueue(OutboundQueueEntry&& entry)
    {
        if (entries_.size() == capacity_)
        {
            return false;
        }
        entries_.push_back(std::move(entry));
        return true;
    }

    bool try_dequeue(OutboundQueueEntry& entry)
    {
        if (entries_.empty())
        {
            return false;
        }
        entry = std::move(entries_.front());
        entries_.pop_front();
        return true;
    }

private:
    std::size_t capacity_;
    std::deque<OutboundQueueEntry> entries_;
};

struct RejectingQueueCalls
{
    std::size_t enqueue_attempts{};
    std::size_t dequeue_attempts{};
};

class RejectingQueue
{
public:
    explicit RejectingQueue(RejectingQueueCalls& calls) : calls_(calls)
    {
    }

    [[nodiscard]] bool enqueue(const OutboundQueueEntry& entry) const
    {
        static_cast<void>(entry);
        ++calls_.enqueue_attempts;
        return false;
    }

    [[nodiscard]] bool try_dequeue(const OutboundQueueEntry& entry) const
    {
        static_cast<void>(entry);
        ++calls_.dequeue_attempts;
        return false;
    }

private:
    RejectingQueueCalls& calls_;
};

class FakeEventFd final : public EventFd
{
public:
    [[nodiscard]] int native_handle() const noexcept override
    {
        return 42;
    }

    std::uint64_t read_notification() override
    {
        if (notifications_ == 0)
        {
            throw std::system_error(
                std::make_error_code(std::errc::resource_unavailable_try_again));
        }
        return std::exchange(notifications_, 0);
    }

    void write_notification() override
    {
        ++notifications_;
        ++write_count_;
    }

    [[nodiscard]] std::size_t write_count() const noexcept
    {
        return write_count_;
    }

private:
    std::uint64_t notifications_{};
    std::size_t write_count_{};
};

class ThrowingEventFd final : public EventFd
{
public:
    [[nodiscard]] int native_handle() const noexcept override
    {
        return 43;
    }

    [[noreturn]] std::uint64_t read_notification() override
    {
        throw std::system_error(std::make_error_code(std::errc::io_error));
    }

    [[noreturn]] void write_notification() override
    {
        throw std::system_error(std::make_error_code(std::errc::io_error));
    }
};

using TestOutboundQueue      = OutboundMessageQueueImpl<BoundedQueue>;
using RejectingOutboundQueue = OutboundMessageQueueImpl<RejectingQueue>;

OutboundMessage make_message()
{
    std::unique_ptr<interface::CallMessageBuilderBase> builder =
        std::make_unique<testing::NiceMock<test::MockCallMessageBuilder>>();
    return OutboundMessage{std::move(builder)};
}

interface::CallMessageBuilderBase* builder_pointer(const OutboundMessage& message)
{
    return std::get<std::unique_ptr<interface::CallMessageBuilderBase>>(message).get();
}

TestOutboundQueue make_queue(const std::size_t capacity, FakeEventFd*& event_fd)
{
    auto event_fd_storage = std::make_unique<FakeEventFd>();
    event_fd              = event_fd_storage.get();
    return TestOutboundQueue{
        WaitableQueue<BoundedQueue>{BoundedQueue{capacity}, std::move(event_fd_storage)}};
}

TestOutboundQueue make_queue_with_throwing_event_fd(const std::size_t capacity)
{
    return TestOutboundQueue{
        WaitableQueue<BoundedQueue>{BoundedQueue{capacity}, std::make_unique<ThrowingEventFd>()}};
}

RejectingOutboundQueue make_rejecting_queue(FakeEventFd*& event_fd, RejectingQueueCalls& calls)
{
    auto event_fd_storage = std::make_unique<FakeEventFd>();
    event_fd              = event_fd_storage.get();
    return RejectingOutboundQueue{
        WaitableQueue<RejectingQueue>{RejectingQueue{calls}, std::move(event_fd_storage)}};
}

} // namespace

TEST(OutboundMessageQueueTest, EnqueuesSingleMessagesAndSignalsTheEventLoop)
{
    FakeEventFd* event_fd        = nullptr;
    auto queue                   = make_queue(2, event_fd);
    auto message                 = make_message();
    auto* const expected_builder = builder_pointer(message);

    EXPECT_EQ(queue.native_handle(), 42);
    ASSERT_TRUE(queue.enqueue_outbound_message(message));
    EXPECT_EQ(builder_pointer(message), nullptr);
    EXPECT_EQ(event_fd->write_count(), 1);
    EXPECT_EQ(queue.drain_notifications(), 1);

    OutboundMessage received;
    ASSERT_TRUE(queue.try_dequeue_outbound_message(received));
    EXPECT_EQ(builder_pointer(received), expected_builder);
    EXPECT_FALSE(queue.try_dequeue_outbound_message(received));
}

TEST(OutboundMessageQueueTest, FlattensBatchesInFifoOrder)
{
    FakeEventFd* event_fd = nullptr;
    auto queue            = make_queue(3, event_fd);
    auto first            = make_message();
    auto second           = make_message();
    auto third            = make_message();
    auto fourth           = make_message();
    const std::vector expected{builder_pointer(first), builder_pointer(second),
                               builder_pointer(third), builder_pointer(fourth)};
    OutboundBatch batch;
    batch.push_back(std::move(second));
    batch.push_back(std::move(third));

    ASSERT_TRUE(queue.enqueue_outbound_message(first));
    ASSERT_TRUE(queue.enqueue_outbound_messages(batch));
    ASSERT_TRUE(queue.enqueue_outbound_message(fourth));
    EXPECT_TRUE(batch.empty());
    EXPECT_EQ(event_fd->write_count(), 3);
    EXPECT_EQ(queue.drain_notifications(), 3);

    for (const auto* expected_builder : expected)
    {
        OutboundMessage received;
        ASSERT_TRUE(queue.try_dequeue_outbound_message(received));
        EXPECT_EQ(builder_pointer(received), expected_builder);
    }
    OutboundMessage received;
    EXPECT_FALSE(queue.try_dequeue_outbound_message(received));
}

TEST(OutboundMessageQueueTest, RejectedSingleMessageRetainsOwnership)
{
    FakeEventFd* event_fd        = nullptr;
    auto queue                   = make_queue(0, event_fd);
    auto message                 = make_message();
    auto* const expected_builder = builder_pointer(message);

    EXPECT_FALSE(queue.enqueue_outbound_message(message));
    EXPECT_EQ(builder_pointer(message), expected_builder);
    EXPECT_EQ(event_fd->write_count(), 0);
}

TEST(OutboundMessageQueueTest, NotificationFailureAfterSingleMessageAcceptanceTransfersOwnership)
{
    auto queue                   = make_queue_with_throwing_event_fd(1);
    auto message                 = make_message();
    auto* const expected_builder = builder_pointer(message);

    EXPECT_THROW(queue.enqueue_outbound_message(message), NotificationFailureAfterEnqueue);
    EXPECT_EQ(builder_pointer(message), nullptr);

    OutboundMessage received;
    ASSERT_TRUE(queue.try_dequeue_outbound_message(received));
    EXPECT_EQ(builder_pointer(received), expected_builder);
    EXPECT_FALSE(queue.try_dequeue_outbound_message(received));
}

TEST(OutboundMessageQueueTest, RejectedBatchRetainsEveryMessage)
{
    FakeEventFd* event_fd = nullptr;
    RejectingQueueCalls calls;
    auto queue = make_rejecting_queue(event_fd, calls);
    OutboundBatch batch;
    batch.push_back(make_message());
    batch.push_back(make_message());
    const std::vector expected{builder_pointer(batch[0]), builder_pointer(batch[1])};

    EXPECT_FALSE(queue.enqueue_outbound_messages(batch));
    ASSERT_EQ(batch.size(), expected.size());
    EXPECT_EQ(builder_pointer(batch[0]), expected[0]);
    EXPECT_EQ(builder_pointer(batch[1]), expected[1]);
    EXPECT_EQ(event_fd->write_count(), 0);
    EXPECT_EQ(calls.enqueue_attempts, 1);
    EXPECT_EQ(calls.dequeue_attempts, 0);
}

TEST(OutboundMessageQueueTest, NotificationFailureAfterBatchAcceptanceTransfersOwnership)
{
    auto queue = make_queue_with_throwing_event_fd(1);
    OutboundBatch batch;
    batch.push_back(make_message());
    batch.push_back(make_message());
    const std::vector expected{builder_pointer(batch[0]), builder_pointer(batch[1])};

    EXPECT_THROW(queue.enqueue_outbound_messages(batch), NotificationFailureAfterEnqueue);

    for (const auto* expected_builder : expected)
    {
        OutboundMessage received;
        ASSERT_TRUE(queue.try_dequeue_outbound_message(received));
        EXPECT_EQ(builder_pointer(received), expected_builder);
    }
    OutboundMessage received;
    EXPECT_FALSE(queue.try_dequeue_outbound_message(received));
}

TEST(OutboundMessageQueueTest, EmptyBatchSucceedsWithoutNotification)
{
    FakeEventFd* event_fd = nullptr;
    auto queue            = make_queue(0, event_fd);
    OutboundBatch batch;

    EXPECT_TRUE(queue.enqueue_outbound_messages(batch));
    EXPECT_EQ(event_fd->write_count(), 0);
    OutboundMessage received;
    EXPECT_FALSE(queue.try_dequeue_outbound_message(received));
}
