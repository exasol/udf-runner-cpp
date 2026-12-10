#pragma once

#include "logging_stream_buffer.hpp"

#include <exasol/udf/v2/mpmc_queue.hpp>

#include <atomic>
#include <cstddef>
#include <optional>

namespace exasol::udf::v2::provider::logging
{

/** Shared queue state for one LoggingProvider. */
class LogState final : public LogRecordSink
{
public:
    explicit LogState(LogFilter filter);

    [[nodiscard]] bool enqueue(LogRecord record) override;
    [[nodiscard]] bool is_enabled(LogSeverity severity) const;
    [[nodiscard]] bool try_dequeue(LogRecord& record);

    /** Stops new commits and returns the number of records accepted before close. */
    [[nodiscard]] std::size_t close();

private:
    class CommitLease final
    {
    public:
        explicit CommitLease(LogState& state);
        ~CommitLease();

        CommitLease(const CommitLease&)            = delete;
        CommitLease& operator=(const CommitLease&) = delete;
        CommitLease(CommitLease&& other) noexcept;
        CommitLease& operator=(CommitLease&&)      = delete;

    private:
        LogState* state;
    };

    [[nodiscard]] std::optional<CommitLease> try_begin_commit();
    void end_commit();

    const LogFilter filter;
    std::atomic<bool> closed = false;
    std::atomic<std::size_t> active_commits = 0;
    std::atomic<std::size_t> accepted_records = 0;
    BlockingMpmcQueue<LogRecord> queue;
};

} // namespace exasol::udf::v2::provider::logging
