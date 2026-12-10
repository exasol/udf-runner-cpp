#pragma once

#include <exasol/udf/v2/provider/logging_provider.h>

#include <ostream>
#include <streambuf>
#include <string>

namespace exasol::udf::v2::provider::logging
{

struct LogRecord
{
    LogSeverity severity;
    std::string text;
};

class LogRecordSink
{
public:
    virtual ~LogRecordSink() = default;

    [[nodiscard]] virtual bool enqueue(LogRecord record) = 0;
};

/**
 * Builds complete records from one producer stream.
 *
 * A newline or sync commits pending text as one record. Newlines are record
 * delimiters and are not included in the submitted text.
 */
class QueueStreamBuf final : public std::streambuf
{
public:
    QueueStreamBuf(LogRecordSink& sink, LogSeverity severity);
    ~QueueStreamBuf() override;

protected:
    std::streamsize xsputn(const char* characters, std::streamsize count) override;
    int_type overflow(int_type character) override;
    int sync() override;

private:
    [[nodiscard]] bool append_character(char character);
    [[nodiscard]] bool commit_record();

    LogRecordSink& sink;
    LogSeverity severity;
    std::string pending;
};

} // namespace exasol::udf::v2::provider::logging
