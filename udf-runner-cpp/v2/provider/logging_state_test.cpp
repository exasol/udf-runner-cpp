#include "logging_state.hpp"

#include <gtest/gtest.h>

#include <ostream>
#include <string>

namespace
{

using exasol::udf::v2::provider::logging::LogFilter;
using exasol::udf::v2::provider::logging::LogLevel;
using exasol::udf::v2::provider::logging::LogRecord;
using exasol::udf::v2::provider::logging::LogSeverity;
using exasol::udf::v2::provider::logging::LogState;
using exasol::udf::v2::provider::logging::QueueStreamBuf;

TEST(LogStateTest, EnqueuesEnabledRecord)
{
    LogState state(LogFilter{LogLevel::Debug});

    ASSERT_TRUE(state.enqueue({LogSeverity::Debug, "received frame"}));

    LogRecord record{LogSeverity::Error, ""};
    ASSERT_TRUE(state.try_dequeue(record));
    EXPECT_EQ(record.severity, LogSeverity::Debug);
    EXPECT_EQ(record.text, "received frame");
}

TEST(LogStateTest, DiscardsDisabledRecordWithoutFailingProducer)
{
    LogState state(LogFilter{LogLevel::Error});

    EXPECT_TRUE(state.enqueue({LogSeverity::Debug, "disabled"}));

    LogRecord record{LogSeverity::Error, ""};
    EXPECT_FALSE(state.try_dequeue(record));
}

TEST(LogStateTest, ReceivesRecordCommittedByQueueStreamBuffer)
{
    LogState state(LogFilter{LogLevel::Debug});
    QueueStreamBuf buffer(state, LogSeverity::Debug);
    std::ostream stream(&buffer);

    stream << "received frame\n";

    LogRecord record{LogSeverity::Error, ""};
    ASSERT_TRUE(state.try_dequeue(record));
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
    LogRecord record{LogSeverity::Error, ""};
    EXPECT_FALSE(state.try_dequeue(record));
}

TEST(LogStateTest, CloseRejectsNewRecordsAndReturnsAcceptedCount)
{
    LogState state(LogFilter{LogLevel::Debug});
    ASSERT_TRUE(state.enqueue({LogSeverity::Notice, "accepted"}));

    EXPECT_EQ(state.close(), 1U);
    EXPECT_TRUE(state.enqueue({LogSeverity::Debug, "rejected"}));

    LogRecord record{LogSeverity::Error, ""};
    ASSERT_TRUE(state.try_dequeue(record));
    EXPECT_EQ(record.text, "accepted");
    EXPECT_FALSE(state.try_dequeue(record));
}

} // namespace
