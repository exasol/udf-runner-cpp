#include <exasol/udf/v2/internal/inbound_message_queue.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <optional>

namespace exasol::udf::v2::internal
{

TEST(InboundMessageQueueTest, WaitStagesMessagesAndDequeuePreservesTheirOrder)
{
    InboundMessageQueue queue;
    InboundMessage call_message{std::unique_ptr<interface::CallMessageView>{}};
    InboundMessage control_message{std::unique_ptr<interface::ControlMessageView>{}};

    ASSERT_TRUE(queue.enqueue(call_message));
    ASSERT_TRUE(queue.enqueue(control_message));

    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::InboundAvailable);
    const auto messages = queue.dequeue_available();

    ASSERT_EQ(messages.size(), 2);
    EXPECT_EQ(messages[0].index(), 0);
    EXPECT_EQ(messages[1].index(), 1);
    EXPECT_TRUE(queue.dequeue_available().empty());
}

TEST(InboundMessageQueueTest, TerminalOutcomeTakesPriorityAndIsLatched)
{
    InboundMessageQueue queue;
    InboundMessage call_message{std::unique_ptr<interface::CallMessageView>{}};
    ASSERT_TRUE(queue.enqueue(call_message));
    ASSERT_TRUE(queue.publish_terminal(interface::ErrorInfo{"transport", "socket closed"}));

    const auto result = queue.wait_until(std::nullopt);

    EXPECT_EQ(result.event, Event::ShutdownRequested);
    ASSERT_TRUE(result.error.has_value());
    EXPECT_EQ(result.error->code(), "transport");
    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::ShutdownRequested);

    const auto messages = queue.dequeue_available();
    ASSERT_EQ(messages.size(), 1);
    EXPECT_EQ(messages[0].index(), 0);
}

TEST(InboundMessageQueueTest, ExpiredDeadlineReturnsDeadlineExpiredWhenEmpty)
{
    InboundMessageQueue queue;
    const auto deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds{1};

    EXPECT_EQ(queue.wait_until(deadline).event, Event::DeadlineExpired);
}

} // namespace exasol::udf::v2::internal
