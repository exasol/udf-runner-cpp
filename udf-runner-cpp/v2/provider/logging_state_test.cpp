#include "logging_state.hpp"

#include <gtest/gtest.h>

#include <ostream>
#include <string>
#include <variant>

namespace
{

using exasol::udf::v2::provider::logging::LogFilter;
using exasol::udf::v2::provider::logging::LogLevel;
using exasol::udf::v2::provider::logging::LogItem;
using exasol::udf::v2::provider::logging::LogRecord;
using exasol::udf::v2::provider::logging::LogSeverity;
using exasol::udf::v2::provider::logging::LogState;
using exasol::udf::v2::provider::logging::QueueStreamBuf;
using exasol::udf::v2::provider::logging::Stop;

TEST(LogStateTest, EnqueuesEnabledRecord)
{
    LogState state(LogFilter{LogLevel::Debug});

    ASSERT_TRUE(state.enqueue({LogSeverity::Debug, "received frame"}));

    LogItem item;
    ASSERT_TRUE(state.try_dequeue(item));
    const auto& record = std::get<LogRecord>(item);
    EXPECT_EQ(record.severity, LogSeverity::Debug);
    EXPECT_EQ(record.text, "received frame");
}

TEST(LogStateTest, DiscardsDisabledRecordWithoutFailingProducer)
{
    LogState state(LogFilter{LogLevel::Error});

    EXPECT_TRUE(state.enqueue({LogSeverity::Debug, "disabled"}));

    LogItem item;
    EXPECT_FALSE(state.try_dequeue(item));
}

TEST(LogStateTest, ReceivesRecordCommittedByQueueStreamBuffer)
{
    LogState state(LogFilter{LogLevel::Debug});
    QueueStreamBuf buffer(state, LogSeverity::Debug);
    std::ostream stream(&buffer);

    stream << "received frame\n";

    LogItem item;
    ASSERT_TRUE(state.try_dequeue(item));
    const auto& record = std::get<LogRecord>(item);
    EXPECT_EQ(record.severity, LogSeverity::Debug);
    EXPECT_EQ(record.text, "received frame");
}

TEST(LogStateTest, DiscardsDisabledRecordCommittedByQueueStreamBuffer)
{
    LogState state(LogFilter{LogLevel::Error});
    QueueStreamBuf buffer(state, LogSeverity::Debug);
    std::ostream stream(&buffer);

    stream << "disabled\n";

    EXPECT_TRUE(stream.good());
    LogItem item;
    EXPECT_FALSE(state.try_dequeue(item));
}

TEST(LogStateTest, CloseRejectsNewRecordsAndReturnsAcceptedCount)
{
    LogState state(LogFilter{LogLevel::Debug});
    ASSERT_TRUE(state.enqueue({LogSeverity::Notice, "accepted"}));

    EXPECT_EQ(state.close(), 1U);
    EXPECT_TRUE(state.enqueue({LogSeverity::Debug, "rejected"}));

    LogItem item;
    ASSERT_TRUE(state.try_dequeue(item));
    EXPECT_EQ(std::get<LogRecord>(item).text, "accepted");
    EXPECT_FALSE(state.try_dequeue(item));
}

TEST(LogStateTest, EnqueuesStopWithAcceptedRecordCount)
{
    LogState state(LogFilter{LogLevel::Debug});

    ASSERT_TRUE(state.enqueue_stop(3));

    LogItem item;
    ASSERT_TRUE(state.try_dequeue(item));
    EXPECT_EQ(std::get<Stop>(item).accepted_records, 3U);
}

} // namespace
