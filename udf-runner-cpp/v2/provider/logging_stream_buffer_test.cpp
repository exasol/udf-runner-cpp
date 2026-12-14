#include "logging_stream_buffer.hpp"

#include <gtest/gtest.h>

#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace
{

using exasol::udf::v2::provider::logging::LogRecord;
using exasol::udf::v2::provider::logging::LogRecordSink;
using exasol::udf::v2::provider::logging::LogSeverity;
using exasol::udf::v2::provider::logging::QueueStreamBuf;

class RecordingLogRecordSink final : public LogRecordSink
{
public:
    [[nodiscard]] bool enqueue(LogRecord record) override
    {
        if (this->fail_enqueue_)
        {
            return false;
        }
        this->records_.push_back(std::move(record));
        return true;
    }

    [[nodiscard]] const std::vector<LogRecord>& records() const
    {
        return this->records_;
    }

    void set_fail_enqueue(const bool value)
    {
        this->fail_enqueue_ = value;
    }

private:
    std::vector<LogRecord> records_;
    bool fail_enqueue_ = false;
};

TEST(QueueStreamBufTest, CommitsNewlineTerminatedTextWithoutDelimiter)
{
    RecordingLogRecordSink sink;
    QueueStreamBuf buffer(sink, LogSeverity::Debug);
    std::ostream stream(&buffer);

    stream << "received frame\n";

    ASSERT_EQ(sink.records().size(), 1U);
    EXPECT_EQ(sink.records()[0].severity, LogSeverity::Debug);
    EXPECT_EQ(sink.records()[0].text, "received frame");
}

TEST(QueueStreamBufTest, SplitsBulkWriteAtEveryNewline)
{
    RecordingLogRecordSink sink;
    QueueStreamBuf buffer(sink, LogSeverity::Notice);
    std::ostream stream(&buffer);

    stream << "first\nsecond\nthird\n";

    ASSERT_EQ(sink.records().size(), 3U);
    EXPECT_EQ(sink.records()[0].text, "first");
    EXPECT_EQ(sink.records()[1].text, "second");
    EXPECT_EQ(sink.records()[2].text, "third");
}

TEST(QueueStreamBufTest, RetainsTextUntilFlush)
{
    RecordingLogRecordSink sink;
    QueueStreamBuf buffer(sink, LogSeverity::Warning);
    std::ostream stream(&buffer);

    stream << "partial";
    EXPECT_TRUE(sink.records().empty());

    stream << std::flush;

    ASSERT_EQ(sink.records().size(), 1U);
    EXPECT_EQ(sink.records()[0].text, "partial");
}

TEST(QueueStreamBufTest, CommitsPendingTextWhenBufferIsDestroyed)
{
    RecordingLogRecordSink sink;
    {
        QueueStreamBuf buffer(sink, LogSeverity::Warning);
        std::ostream stream(&buffer);

        stream << "partial";
    }

    ASSERT_EQ(sink.records().size(), 1U);
    EXPECT_EQ(sink.records()[0].text, "partial");
}

TEST(QueueStreamBufTest, CombinesWritesBeforeRecordBoundary)
{
    RecordingLogRecordSink sink;
    QueueStreamBuf buffer(sink, LogSeverity::Error);
    std::ostream stream(&buffer);

    stream << "first" << " second" << std::endl;

    ASSERT_EQ(sink.records().size(), 1U);
    EXPECT_EQ(sink.records()[0].text, "first second");
}

TEST(QueueStreamBufTest, MarksStreamFailedWhenSinkRejectsRecord)
{
    RecordingLogRecordSink sink;
    sink.set_fail_enqueue(true);
    QueueStreamBuf buffer(sink, LogSeverity::Error);
    std::ostream stream(&buffer);

    stream << "unavailable\n";

    EXPECT_TRUE(stream.bad());
}

} // namespace
