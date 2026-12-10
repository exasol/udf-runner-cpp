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
    if (!this->queue.enqueue(std::move(record)))
    {
        return false;
    }
    this->accepted_records.fetch_add(1, std::memory_order_release);
    return true;
}

bool LogState::is_enabled(const LogSeverity severity) const
{
    return this->filter.allows(severity);
}

bool LogState::try_dequeue(LogRecord& record)
{
    return this->queue.try_dequeue(record);
}

std::size_t LogState::close()
{
    this->closed.store(true, std::memory_order_release);

    std::size_t active = this->active_commits.load(std::memory_order_acquire);
    while (active != 0)
    {
        this->active_commits.wait(active, std::memory_order_acquire);
        active = this->active_commits.load(std::memory_order_acquire);
    }
    return this->accepted_records.load(std::memory_order_acquire);
}

LogState::CommitLease::CommitLease(LogState& state) : state(&state)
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
    if (this->closed.load(std::memory_order_acquire))
    {
        return std::nullopt;
    }

    this->active_commits.fetch_add(1, std::memory_order_acquire);
    if (this->closed.load(std::memory_order_acquire))
    {
        this->end_commit();
        return std::nullopt;
    }
    return CommitLease(*this);
}

void LogState::end_commit()
{
    if (this->active_commits.fetch_sub(1, std::memory_order_release) == 1)
    {
        this->active_commits.notify_all();
    }
}

} // namespace exasol::udf::v2::provider::logging
