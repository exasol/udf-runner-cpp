#pragma once

#include "logging_stream_buffer.hpp"

#include <exasol/udf/v2/third_party/moodycamel/mpmc_queue.hpp>

#include <atomic>
#include <cstddef>
#include <optional>
#include <variant>

namespace exasol::udf::v2::provider::logging
{

struct Stop final
{
    std::size_t accepted_records;
};

using LogItem = std::variant<LogRecord, Stop>;

/** Shared queue state for one LoggingProvider. */
class LogState final : public LogRecordSink
{
public:
    explicit LogState(LogFilter filter);

    [[nodiscard]] bool enqueue(LogRecord record) override;
    [[nodiscard]] bool is_enabled(LogSeverity severity) const;
    [[nodiscard]] bool try_dequeue(LogItem& item);
    void wait_dequeue(LogItem& item);

    /** Stops new commits and returns the number of records accepted before close. */
    [[nodiscard]] std::size_t close();
    [[nodiscard]] bool enqueue_stop(std::size_t accepted_record_count);

private:
    class CommitLease final
    {
    public:
        explicit CommitLease(LogState& state);
        ~CommitLease();

        CommitLease(const CommitLease&)            = delete;
        CommitLease& operator=(const CommitLease&) = delete;
        CommitLease(CommitLease&& other) noexcept;
        CommitLease& operator=(CommitLease&&) = delete;

    private:
        LogState* state;
    };

    [[nodiscard]] std::optional<CommitLease> try_begin_commit();
    void end_commit();

    const LogFilter filter;
    std::atomic<bool> closed                  = false;
    std::atomic<std::size_t> active_commits   = 0;
    std::atomic<std::size_t> accepted_records = 0;
    BlockingMpmcQueue<LogItem> queue;
};

} // namespace exasol::udf::v2::provider::logging
