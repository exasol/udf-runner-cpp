#include <exasol/udf/v2/provider/logging_provider.h>

#include <cstdlib>
#include <iostream>
#include <streambuf>

namespace exasol::udf::v2::provider::logging
{

namespace
{
    LogLevel log_level_from_environment()
    {
        const char* value = std::getenv("UDF_LOG_LEVEL");
        if (value == nullptr || value[0] == '\0' || value[1] != '\0')
        {
            return LogLevel::Error;
        }
        switch (value[0])
        {
        case '2':
            return LogLevel::Notice;
        case '3':
            return LogLevel::Debug;
        case '4':
            return LogLevel::Verbose;
        case '1':
        default:
            return LogLevel::Error;
        }
    }

    class NullBuffer final : public std::streambuf
    {
    protected:
        int_type overflow(int_type character) override
        {
            return traits_type::not_eof(character);
        }
    };

    std::ostream& disabled_stream()
    {
        static NullBuffer buffer;
        static std::ostream stream(&buffer);
        return stream;
    }

} // namespace

LogFilter::LogFilter(const LogLevel level) : level(level)
{
}

bool LogFilter::allows(const LogSeverity severity) const
{
    switch (severity)
    {
    case LogSeverity::Error:
    case LogSeverity::Warning:
        return true;
    case LogSeverity::Notice:
        return this->level >= LogLevel::Notice;
    case LogSeverity::Debug:
        return this->level >= LogLevel::Debug;
    case LogSeverity::Verbose:
        return this->level >= LogLevel::Verbose;
    }
    return false;
}

LogFilter create_log_filter_from_environment()
{
    return LogFilter(log_level_from_environment());
}

LoggingProvider::LoggingProvider(LogFilter filter) : filter(filter)
{
}

std::ostream& LoggingProvider::warning()
{
    return std::cerr;
}

std::ostream& LoggingProvider::error()
{
    return std::cerr;
}

std::ostream& LoggingProvider::notice()
{
    return this->isNoticeEnabled() ? std::cerr : disabled_stream();
}

std::ostream& LoggingProvider::debug()
{
    return this->isDebugEnabled() ? std::cerr : disabled_stream();
}

std::ostream& LoggingProvider::verbose()
{
    return this->isVerboseEnabled() ? std::cerr : disabled_stream();
}

bool LoggingProvider::isNoticeEnabled() const
{
    return this->filter.allows(LogSeverity::Notice);
}

bool LoggingProvider::isDebugEnabled() const
{
    return this->filter.allows(LogSeverity::Debug);
}

bool LoggingProvider::isVerboseEnabled() const
{
#ifndef NDEBUG
    return this->filter.allows(LogSeverity::Verbose);
#else
    return false;
#endif
}

} // namespace exasol::udf::v2::provider::logging
