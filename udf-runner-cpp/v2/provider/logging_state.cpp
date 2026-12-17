#include "logging_state.hpp"

#include <utility>

namespace exasol::udf::v2::provider::logging
{

LogState::LogState(LogFilter filter) : filter(filter)
{
}

bool LogState::enqueue(LogRecord record)
{
    const auto lease = this->try_begin_commit();
    if (!lease.has_value() || !this->filter.allows(record.severity))
    {
        return true;
    }
    if (!this->queue.enqueue(LogItem{std::move(record)}))
    {
        return false;
    }
    this->accepted_records.fetch_add(1);
    return true;
}

bool LogState::is_enabled(const LogSeverity severity) const
{
    return this->filter.allows(severity);
}

bool LogState::try_dequeue(LogItem& item)
{
    return this->queue.try_dequeue(item);
}

void LogState::wait_dequeue(LogItem& item)
{
    this->queue.wait_dequeue(item);
}

std::size_t LogState::close()
{
    this->closed.store(true);

    std::size_t active = this->active_commits.load();
    while (active != 0)
    {
        this->active_commits.wait(active);
        active = this->active_commits.load();
    }
    return this->accepted_records.load();
}

bool LogState::enqueue_stop(const std::size_t accepted_record_count)
{
    return this->queue.enqueue(LogItem{Stop{accepted_record_count}});
}

LogState::CommitLease::CommitLease(LogState& log_state) : state(&log_state)
{
}

LogState::CommitLease::~CommitLease()
{
    if (this->state != nullptr)
    {
        this->state->end_commit();
    }
}

LogState::CommitLease::CommitLease(CommitLease&& other) noexcept
    : state(std::exchange(other.state, nullptr))
{
}

std::optional<LogState::CommitLease> LogState::try_begin_commit()
{
    if (this->closed.load())
    {
        return std::nullopt;
    }

    this->active_commits.fetch_add(1);
    if (this->closed.load())
    {
        this->end_commit();
        return std::nullopt;
    }
    return CommitLease(*this);
}

void LogState::end_commit()
{
    if (this->active_commits.fetch_sub(1) == 1)
    {
        this->active_commits.notify_all();
    }
}

} // namespace exasol::udf::v2::provider::logging
