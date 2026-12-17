#include <exasol/udf/v2/internal/inbound_message_queue_impl.hpp>
#include <exasol/udf/v2/internal/inbound_queue_facade.hpp>
#include <recording_logging_provider.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace exasol::udf::v2::internal
{

namespace
{

    class UnexpectedWaitOnRejectingQueue final : public std::exception
    {
    public:
        [[nodiscard]] const char* what() const noexcept override
        {
            return "Unexpected wait on rejecting queue";
        }
    };

    class RejectingInboundQueueFacade final : public InboundQueueFacade
    {
    public:
        [[nodiscard]] bool enqueue(InboundQueueEntry&& entry) override
        {
            ++enqueue_calls_;
            observed_entry_ = std::move(entry);
            return false;
        }

        [[nodiscard]] bool try_dequeue(InboundQueueEntry& entry) override
        {
            static_cast<void>(entry);
            return false;
        }

        [[noreturn]] void wait_dequeue(InboundQueueEntry& entry) override
        {
            static_cast<void>(entry);
            throw UnexpectedWaitOnRejectingQueue{};
        }

        [[nodiscard]] bool wait_dequeue_timed(InboundQueueEntry& entry,
                                              std::chrono::microseconds timeout) override
        {
            static_cast<void>(entry);
            static_cast<void>(timeout);
            return false;
        }

        [[nodiscard]] std::size_t enqueue_calls() const noexcept
        {
            return enqueue_calls_;
        }

        [[nodiscard]] std::size_t last_entry_index() const noexcept
        {
            return observed_entry_->index();
        }

    private:
        std::size_t enqueue_calls_{0};
        InboundQueueEntry observed_entry_;
    };

} // namespace

TEST(InboundMessageQueueTest, WaitStagesMessagesAndDequeuePreservesTheirOrder)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    InboundMessage call_message{std::unique_ptr<interface::CallMessageView>{}};
    InboundMessage control_message{std::unique_ptr<interface::ControlMessageView>{}};

    queue.enqueue(std::move(call_message));
    queue.enqueue(std::move(control_message));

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

    queue.enqueue(std::move(call_message));
    queue.enqueue(std::move(control_message));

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
        queue.enqueue(std::move(message));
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
        queue.enqueue(std::move(message));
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
    queue.enqueue(std::move(message));
    ASSERT_EQ(queue.wait_until(std::nullopt).event, Event::InboundAvailable);

    const BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested};
    queue.enqueue(terminal_result);

    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::ShutdownRequested);
    EXPECT_EQ(queue.dequeue_available().size(), 1);
}

TEST(InboundMessageQueueTest, TerminalOutcomeAlreadyQueuedWinsOverExpiredDeadline)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    const BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested};
    queue.enqueue(terminal_result);
    const auto deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds{1};

    EXPECT_EQ(queue.wait_until(deadline).event, Event::ShutdownRequested);
}

TEST(InboundMessageQueueTest, TerminalOutcomeTakesPriorityAndIsLatched)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    InboundMessage call_message{std::unique_ptr<interface::CallMessageView>{}};
    queue.enqueue(std::move(call_message));
    BackgroundThreadResult first_terminal_result{
        .event = Event::ShutdownRequested,
        .error = interface::ErrorInfo{"transport", "socket closed"}};
    BackgroundThreadResult second_terminal_result{.event = Event::ShutdownRequested};
    queue.enqueue(first_terminal_result);
    queue.enqueue(second_terminal_result);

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

TEST(InboundMessageQueueTest, InboundMessagesAfterTerminalOutcomeAreDiscarded)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    const BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested};
    queue.enqueue(terminal_result);
    InboundMessage queued_after_terminal{std::unique_ptr<interface::CallMessageView>{}};
    queue.enqueue(std::move(queued_after_terminal));

    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::ShutdownRequested);

    InboundMessage enqueued_after_latch{std::unique_ptr<interface::CallMessageView>{}};
    queue.enqueue(std::move(enqueued_after_latch));
    EXPECT_TRUE(queue.dequeue_available().empty());
    EXPECT_EQ(queue.wait_until(std::nullopt).event, Event::ShutdownRequested);
    EXPECT_NE(logging_provider.messages().find("Ignoring inbound message"), std::string::npos);
}

TEST(InboundMessageQueueTest, EnqueueRejectsNonterminalBackgroundEvents)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    const BackgroundThreadResult invalid_result{.event = Event::DeadlineExpired};

    EXPECT_DEATH(static_cast<void>(queue.enqueue(invalid_result)), "Assertion failed");
}

TEST(InboundMessageQueueTest, MessageEnqueueThrowsBadAllocWhenQueueFacadeRejectsEntry)
{
    test_utils::RecordingLoggingProvider logging_provider;
    auto queue_facade                   = std::make_unique<RejectingInboundQueueFacade>();
    const auto* const queue_facade_view = queue_facade.get();
    InboundMessageQueueImpl queue{logging_provider, std::move(queue_facade)};
    InboundMessage message{std::unique_ptr<interface::CallMessageView>{}};

    EXPECT_THROW(queue.enqueue(std::move(message)), std::bad_alloc);
    EXPECT_EQ(queue_facade_view->enqueue_calls(), 1);
    EXPECT_EQ(queue_facade_view->last_entry_index(), 0);
}

TEST(InboundMessageQueueTest, TerminalEnqueueThrowsBadAllocWhenQueueFacadeRejectsEntry)
{
    test_utils::RecordingLoggingProvider logging_provider;
    auto queue_facade                   = std::make_unique<RejectingInboundQueueFacade>();
    const auto* const queue_facade_view = queue_facade.get();
    InboundMessageQueueImpl queue{logging_provider, std::move(queue_facade)};
    const BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested};

    EXPECT_THROW(queue.enqueue(terminal_result), std::bad_alloc);
    EXPECT_EQ(queue_facade_view->enqueue_calls(), 1);
    EXPECT_EQ(queue_facade_view->last_entry_index(), 1);
}

TEST(InboundMessageQueueTest, TerminalOutcomeWithoutErrorIsLatched)
{
    test_utils::RecordingLoggingProvider logging_provider;
    InboundMessageQueueImpl queue{logging_provider};
    BackgroundThreadResult terminal_result{.event = Event::ShutdownRequested};
    queue.enqueue(terminal_result);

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
    queue.enqueue(terminal_result);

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
        queue.enqueue(terminal_result);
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
    queue.enqueue(std::move(message));

    EXPECT_EQ(queue.wait_until(std::chrono::steady_clock::now()).event, Event::InboundAvailable);
    EXPECT_EQ(queue.dequeue_available().size(), 1);
}

} // namespace exasol::udf::v2::internal
