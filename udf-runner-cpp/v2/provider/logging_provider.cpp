#include <exasol/udf/v2/provider/logging_provider.h>

#include "logging_state.hpp"

#include <cstdlib>
#include <cstdio>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <streambuf>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace exasol::udf::v2::provider::logging
{

namespace
{
    class ThreadLocalLogStream final
    {
    public:
        ThreadLocalLogStream(std::shared_ptr<LogState> state, const LogSeverity severity)
            : state(std::move(state)),
              severity(severity),
              buffer(*this->state, severity),
              stream(&buffer)
        {
        }

        [[nodiscard]] bool matches(const std::shared_ptr<LogState>& other_state,
                                   const LogSeverity other_severity) const
        {
            return this->state == other_state && this->severity == other_severity;
        }

        [[nodiscard]] std::ostream& output()
        {
            return this->stream;
        }

    private:
        std::shared_ptr<LogState> state;
        LogSeverity severity;
        QueueStreamBuf buffer;
        std::ostream stream;
    };

    std::ostream& thread_local_stream(const std::shared_ptr<LogState>& state,
                                      const LogSeverity severity)
    {
        thread_local std::vector<std::unique_ptr<ThreadLocalLogStream>> streams;
        for (const auto& candidate : streams)
        {
            if (candidate->matches(state, severity))
            {
                return candidate->output();
            }
        }

        streams.push_back(std::make_unique<ThreadLocalLogStream>(state, severity));
        return streams.back()->output();
    }

    const char* severity_label(const LogSeverity severity)
    {
        using enum LogSeverity;
        switch (severity)
        {
            case Error:
                return "ERROR";
            case Warning:
                return "WARNING";
            case Notice:
                return "NOTICE";
            case Debug:
                return "DEBUG";
            case Verbose:
                return "VERBOSE";
        }
        std::terminate();
    }

    void write_record(const LogRecord& record)
    {
        std::string line = "[";
        line += severity_label(record.severity);
        line += "] ";
        line += record.text;
        line += '\n';
        std::cerr << line;
    }

    void writer_loop(const std::shared_ptr<LogState>& state)
    {
        std::size_t written_records = 0;
        std::optional<std::size_t> expected_records;

        while (!expected_records.has_value() || written_records < expected_records.value())
        {
            LogItem item;
            state->wait_dequeue(item);
            if (const auto* record = std::get_if<LogRecord>(&item); record != nullptr)
            {
                write_record(*record);
                ++written_records;
            }
            else
            {
                expected_records = std::get<Stop>(item).accepted_records;
            }
        }
    }

    [[noreturn]] void terminate_after_stop_enqueue_failure()
    {
        constexpr std::string_view message =
            "fatal: logging shutdown signal could not be enqueued\n";
        static_cast<void>(std::fwrite(message.data(), 1, message.size(), stderr));
        static_cast<void>(std::fflush(stderr));
        std::terminate();
    }

    LogLevel log_level_from_environment()
    {
        using enum LogLevel;
        const char* value = std::getenv("UDF_LOG_LEVEL");
        if (value == nullptr || value[0] == '\0' || value[1] != '\0')
        {
            return Error;
        }
        switch (value[0])
        {
            case '2':
                return Notice;
            case '3':
                return Debug;
            case '4':
                return Verbose;
            case '1':
            default:
                return Error;
        }
    }

#ifdef NDEBUG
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
        thread_local NullBuffer buffer;
        thread_local std::ostream stream(&buffer);
        return stream;
    }
#endif

} // namespace

LogFilter::LogFilter(const LogLevel level) : level(level)
{
}

bool LogFilter::allows(const LogSeverity severity) const
{
    using enum LogSeverity;
    switch (severity)
    {
        case Error:
        case Warning:
            return true;
        case Notice:
            return this->level >= LogLevel::Notice;
        case Debug:
            return this->level >= LogLevel::Debug;
        case Verbose:
            return this->level >= LogLevel::Verbose;
    }
    return false;
}

LogFilter create_log_filter_from_environment()
{
    return LogFilter(log_level_from_environment());
}

LoggingProvider::LoggingProvider() : LoggingProvider(create_log_filter_from_environment())
{
}

LoggingProvider::LoggingProvider(LogFilter filter)
    : state(std::make_shared<LogState>(filter)), writer(writer_loop, state)
{
}

LoggingProvider::~LoggingProvider()
{
    if (const std::size_t accepted_records = this->state->close();
        !this->state->enqueue_stop(accepted_records))
    {
        terminate_after_stop_enqueue_failure();
    }
    this->writer.join();
}

std::ostream& LoggingProvider::warning()
{
    return thread_local_stream(this->state, LogSeverity::Warning);
}

std::ostream& LoggingProvider::error()
{
    return thread_local_stream(this->state, LogSeverity::Error);
}

std::ostream& LoggingProvider::notice()
{
    return thread_local_stream(this->state, LogSeverity::Notice);
}

std::ostream& LoggingProvider::debug()
{
    return thread_local_stream(this->state, LogSeverity::Debug);
}

std::ostream& LoggingProvider::verbose()
{
#ifndef NDEBUG
    return thread_local_stream(this->state, LogSeverity::Verbose);
#else
    return disabled_stream();
#endif
}

bool LoggingProvider::isNoticeEnabled() const
{
    return this->state->is_enabled(LogSeverity::Notice);
}

bool LoggingProvider::isDebugEnabled() const
{
    return this->state->is_enabled(LogSeverity::Debug);
}

bool LoggingProvider::isVerboseEnabled() const
{
#ifndef NDEBUG
    return this->state->is_enabled(LogSeverity::Verbose);
#else
    return false;
#endif
}

} // namespace exasol::udf::v2::provider::logging
