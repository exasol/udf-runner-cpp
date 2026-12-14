#include <exasol/udf/v2/internal/inbound_message_queue_impl.hpp>
#include <recording_logging_provider.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace exasol::udf::v2::internal
{

TEST(InboundMessageQueueTest, WaitStagesMessagesAndDequeuePreservesTheirOrder)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    InboundMessage call_message{std::unique_ptr<interface::CallMessageView>{}};
    InboundMessage control_message{std::unique_ptr<interface::ControlMessageView>{}};

    ASSERT_TRUE(queue.enqueue(call_message));
    ASSERT_TRUE(queue.enqueue(control_message));

    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::InboundAvailable);
    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::InboundAvailable);
    const auto messages = queue.dequeue_available();

    ASSERT_EQ(messages.size(), 2);
    EXPECT_EQ(messages[0].index(), 0);
    EXPECT_EQ(messages[1].index(), 1);
    EXPECT_TRUE(queue.dequeue_available().empty());
}

TEST(InboundMessageQueueTest, DequeueAvailableDrainsQueuedMessagesWithoutWaiting)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    InboundMessage call_message{std::unique_ptr<interface::CallMessageView>{}};
    InboundMessage control_message{std::unique_ptr<interface::ControlMessageView>{}};

    ASSERT_TRUE(queue.enqueue(call_message));
    ASSERT_TRUE(queue.enqueue(control_message));

    const auto messages = queue.dequeue_available();

    ASSERT_EQ(messages.size(), 2);
    EXPECT_EQ(messages[0].index(), 0);
    EXPECT_EQ(messages[1].index(), 1);
    EXPECT_EQ(queue.wait_until(std::chrono::steady_clock::now()).event, Event::DeadlineExpired);
}

TEST(InboundMessageQueueTest, DequeuePreservesOrderAcrossQueueGrowthAndReuse)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    constexpr std::size_t batch_size = 64;

    for (std::size_t index = 0; index < batch_size; ++index)
    {
        InboundMessage message =
            index % 2 == 0 ? InboundMessage{std::unique_ptr<interface::CallMessageView>{}}
                           : InboundMessage{std::unique_ptr<interface::ControlMessageView>{}};
        ASSERT_TRUE(queue.enqueue(message));
    }

    auto messages = queue.dequeue_available();
    ASSERT_EQ(messages.size(), batch_size);
    for (std::size_t index = 0; index < batch_size; ++index)
    {
        EXPECT_EQ(messages[index].index(), index % 2);
    }

    for (std::size_t index = 0; index < batch_size; ++index)
    {
        InboundMessage message =
            index % 2 == 0 ? InboundMessage{std::unique_ptr<interface::CallMessageView>{}}
                           : InboundMessage{std::unique_ptr<interface::ControlMessageView>{}};
        ASSERT_TRUE(queue.enqueue(message));
    }

    messages = queue.dequeue_available();
    ASSERT_EQ(messages.size(), batch_size);
    for (std::size_t index = 0; index < batch_size; ++index)
    {
        EXPECT_EQ(messages[index].index(), index % 2);
    }
}

TEST(InboundMessageQueueTest, TerminalOutcomeTakesPriorityWhenMessagesAreAlreadyStaged)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    InboundMessage message{std::unique_ptr<interface::CallMessageView>{}};
    ASSERT_TRUE(queue.enqueue(message));
    ASSERT_EQ(queue.wait_until(std::nullopt).event, Event::InboundAvailable);

    const BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested};
    ASSERT_TRUE(queue.enqueue(terminal_result));

    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::ShutdownRequested);
    EXPECT_EQ(queue.dequeue_available().size(), 1);
}

TEST(InboundMessageQueueTest, TerminalOutcomeAlreadyQueuedWinsOverExpiredDeadline)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    const BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested};
    ASSERT_TRUE(queue.enqueue(terminal_result));
    const auto deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds{1};

    EXPECT_EQ(queue.wait_until(deadline).event, Event::ShutdownRequested);
}

TEST(InboundMessageQueueTest, TerminalOutcomeTakesPriorityAndIsLatched)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    InboundMessage call_message{std::unique_ptr<interface::CallMessageView>{}};
    ASSERT_TRUE(queue.enqueue(call_message));
    BackgroundThreadResult first_terminal_result{
        .event = Event::ShutdownRequested,
        .error = interface::ErrorInfo{"transport", "socket closed"}};
    BackgroundThreadResult second_terminal_result{.event = Event::ShutdownRequested};
    ASSERT_TRUE(queue.enqueue(first_terminal_result));
    ASSERT_TRUE(queue.enqueue(second_terminal_result));

    const auto result = queue.wait_until(std::nullopt);

    EXPECT_EQ(result.event, Event::ShutdownRequested);
    ASSERT_TRUE(result.error.has_value());
    EXPECT_EQ(result.error->code(), "transport");
    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::ShutdownRequested);
    EXPECT_NE(logging_provider.messages().find("Ignoring additional terminal result"),
              std::string::npos);

    const auto messages = queue.dequeue_available();
    ASSERT_EQ(messages.size(), 1);
    EXPECT_EQ(messages[0].index(), 0);
}

TEST(InboundMessageQueueTest, EnqueueRejectsNonterminalBackgroundEvents)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    const BackgroundThreadResult invalid_result{.event = Event::DeadlineExpired};

    EXPECT_DEATH(static_cast<void>(queue.enqueue(invalid_result)), "Assertion failed");
}

TEST(InboundMessageQueueTest, TerminalOutcomeWithoutErrorIsLatched)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested};
    ASSERT_TRUE(queue.enqueue(terminal_result));

    const auto result = queue.wait_until(std::nullopt);

    EXPECT_EQ(result.event, Event::ShutdownRequested);
    EXPECT_FALSE(result.error.has_value());
}

TEST(InboundMessageQueueTest, RepeatedWaitReturnsTheLatchedTerminalError)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested,
                                           .error = interface::ErrorInfo{"transport", "closed"}};
    ASSERT_TRUE(queue.enqueue(terminal_result));

    ASSERT_EQ(queue.wait_until(std::nullopt).event, Event::ShutdownRequested);
    const auto repeated_result = queue.wait_until(std::nullopt);

    EXPECT_EQ(repeated_result.event, Event::ShutdownRequested);
    ASSERT_TRUE(repeated_result.error.has_value());
    EXPECT_EQ(repeated_result.error->code(), "transport");
    EXPECT_EQ(repeated_result.error->message(), "closed");
}

TEST(InboundMessageQueueTest, ExpiredDeadlineReturnsDeadlineExpiredWhenEmpty)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    const auto deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds{1};

    EXPECT_EQ(queue.wait_until(deadline).event, Event::DeadlineExpired);
}

TEST(InboundMessageQueueTest, RepeatedShortDeadlinesExpireWhenQueueRemainsEmpty)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};

    for (std::size_t attempt = 0; attempt < 100; ++attempt)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds{1};
        EXPECT_EQ(queue.wait_until(deadline).event, Event::DeadlineExpired);
    }
}

TEST(InboundMessageQueueTest, InjectedClockAdvancesAcrossSubMicrosecondDeadline)
{
    test_utils::RecordingLoggingProvider logging_provider;
    const auto deadline = std::chrono::steady_clock::time_point{} + std::chrono::seconds{1};
    auto clock_calls    = 0;
    InboundMessageQueueImpl queue{
        logging_provider, [&clock_calls, deadline] {
            ++clock_calls;
            return clock_calls == 1 ? deadline - std::chrono::nanoseconds{1} : deadline;
        }};

    EXPECT_EQ(queue.wait_until(deadline).event, Event::DeadlineExpired);
    EXPECT_EQ(clock_calls, 2);
}

TEST(InboundMessageQueueTest, FutureDeadlineReturnsDeadlineExpiredWhenQueueRemainsEmpty)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{1};

    EXPECT_EQ(queue.wait_until(deadline).event, Event::DeadlineExpired);
}

TEST(InboundMessageQueueTest, FutureDeadlineReturnsWhenTerminalOutcomeArrives)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    std::jthread producer([&queue] {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        BackgroundThreadResult terminal_result{
            .event = Event::ShutdownRequested,
            .error = interface::ErrorInfo{"transport", "closed"}};
        EXPECT_TRUE(queue.enqueue(terminal_result));
    });

    const auto result =
        queue.wait_until(std::chrono::steady_clock::now() + std::chrono::seconds{1});
    EXPECT_EQ(result.event, Event::ShutdownRequested);
    ASSERT_TRUE(result.error.has_value());
    EXPECT_EQ(result.error->message(), "closed");
}

TEST(InboundMessageQueueTest, ExpiredDeadlineStillReturnsAnAlreadyQueuedMessage)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    InboundMessage message{std::unique_ptr<interface::CallMessageView>{}};
    ASSERT_TRUE(queue.enqueue(message));

    EXPECT_EQ(queue.wait_until(std::chrono::steady_clock::now()).event, Event::InboundAvailable);
    EXPECT_EQ(queue.dequeue_available().size(), 1);
}

} // namespace exasol::udf::v2::internal
