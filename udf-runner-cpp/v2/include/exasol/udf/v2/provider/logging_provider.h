#ifndef EXASOL_UDF_V2_PROVIDER_LOGGING_PROVIDER_H
#define EXASOL_UDF_V2_PROVIDER_LOGGING_PROVIDER_H

#include <memory>
#include <ostream>
#include <thread>

namespace exasol::udf::v2::provider::logging
{

class LogState;

enum class LogSeverity
{
    Error,
    Warning,
    Notice,
    Debug,
    Verbose
};

enum class LogLevel
{
    Error = 1,
    Notice,
    Debug,
    Verbose
};

/** Immutable severity filter for a logging provider. */
class LogFilter final
{
public:
    explicit LogFilter(LogLevel level);

    [[nodiscard]] bool allows(LogSeverity severity) const;

private:
    LogLevel level;
};

/** Creates a filter from UDF_LOG_LEVEL. Unset or invalid values select Error. */
[[nodiscard]] LogFilter create_log_filter_from_environment();

/**
 Abstract interface for severity-specific log streams.
 Disabled streams discard output.
 */
class LoggingProviderIf
{
public:
    virtual ~LoggingProviderIf()                           = default;
    LoggingProviderIf()                                    = default;
    LoggingProviderIf(const LoggingProviderIf&)            = delete;
    LoggingProviderIf& operator=(const LoggingProviderIf&) = delete;
    LoggingProviderIf(LoggingProviderIf&&)                 = delete;
    LoggingProviderIf& operator=(LoggingProviderIf&&)      = delete;
    virtual std::ostream& error()                          = 0;
    virtual std::ostream& warning()                        = 0;
    virtual std::ostream& notice()                         = 0;
    virtual std::ostream& debug()                          = 0;
    virtual std::ostream& verbose()                        = 0;
    [[nodiscard]] virtual bool isNoticeEnabled() const = 0; // NOLINT(readability-identifier-naming)
    [[nodiscard]] virtual bool isDebugEnabled() const  = 0; // NOLINT(readability-identifier-naming)
    // NOLINTNEXTLINE(readability-identifier-naming)
    [[nodiscard]] virtual bool isVerboseEnabled() const = 0;
};

/**
 * Writes enabled messages to stderr. Verbose logging is disabled in release builds.
 */
class LoggingProvider final : public LoggingProviderIf
{
public:
    LoggingProvider();
    explicit LoggingProvider(LogFilter filter);
    LoggingProvider(const LoggingProvider&)            = delete;
    LoggingProvider& operator=(const LoggingProvider&) = delete;
    LoggingProvider(LoggingProvider&&)                 = delete;
    LoggingProvider& operator=(LoggingProvider&&)      = delete;
    ~LoggingProvider() override;

    std::ostream& error() override;
    std::ostream& warning() override;
    std::ostream& notice() override;
    std::ostream& debug() override;
    std::ostream& verbose() override;
    [[nodiscard]] bool isNoticeEnabled() const override;
    [[nodiscard]] bool isDebugEnabled() const override;
    [[nodiscard]] bool isVerboseEnabled() const override;

private:
    std::shared_ptr<LogState> state;
    std::jthread writer;
};


} // namespace exasol::udf::v2::provider::logging

#endif // EXASOL_UDF_V2_PROVIDER_LOGGING_PROVIDER_H
