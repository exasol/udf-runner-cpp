#include "logging_stream_buffer.hpp"

#include <exception>
#include <utility>

namespace exasol::udf::v2::provider::logging
{

QueueStreamBuf::QueueStreamBuf(LogRecordSink& sink, const LogSeverity severity)
    : sink(sink), severity(severity)
{
}

QueueStreamBuf::~QueueStreamBuf()
{
    if (this->sync() != 0)
    {
        std::terminate();
    }
}

// NOSONAR: std::streambuf requires this pointer/count virtual override.
std::streamsize QueueStreamBuf::xsputn(const char* const characters, const std::streamsize count)
{
    for (std::streamsize index = 0; index < count; ++index)
    {
        if (!this->append_character(characters[index]))
        {
            return index;
        }
    }
    return count;
}

QueueStreamBuf::int_type QueueStreamBuf::overflow(const int_type character)
{
    if (traits_type::eq_int_type(character, traits_type::eof()))
    {
        return traits_type::not_eof(character);
    }
    return this->append_character(traits_type::to_char_type(character)) ? character
                                                                        : traits_type::eof();
}

int QueueStreamBuf::sync()
{
    return this->commit_record() ? 0 : -1;
}

bool QueueStreamBuf::append_character(const char character)
{
    this->pending += character;
    return character != '\n' || this->commit_record();
}

bool QueueStreamBuf::commit_record()
{
    if (this->pending.empty())
    {
        return true;
    }
    if (this->pending.back() == '\n')
    {
        this->pending.pop_back();
    }
    if (this->pending.empty())
    {
        return true;
    }

    LogRecord record{this->severity, std::move(this->pending)};
    this->pending.clear();
    return this->sink.enqueue(std::move(record));
}

} // namespace exasol::udf::v2::provider::logging
