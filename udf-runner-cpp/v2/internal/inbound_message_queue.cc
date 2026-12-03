#include <exasol/udf/v2/internal/inbound_message_queue.hpp>

#include <chrono>
#include <memory>
#include <utility>
#include <variant>

namespace exasol::udf::v2::internal
{

bool InboundMessageQueue::enqueue(InboundMessage& message)
{
    auto entry = std::make_shared<EntryValue>(std::in_place_index<0>, std::move(message));
    if (queue_.enqueue(entry))
    {
        return true;
    }
    message = std::move(std::get<InboundMessage>(*entry));
    return false;
}

bool InboundMessageQueue::publish_terminal(std::optional<interface::ErrorInfo> error)
{
    auto result = std::make_unique<BackgroundThreadResult>(
        BackgroundThreadResult{.event = Event::ShutdownRequested, .error = std::move(error)});
    auto entry = std::make_shared<EntryValue>(std::in_place_index<1>, std::move(result));
    return queue_.enqueue(entry);
}

BackgroundThreadResult InboundMessageQueue::wait_until(
    const std::optional<Clock::time_point> deadline)
{
    if (terminal_result_.has_value())
    {
        return current_result();
    }

    collect_available();
    if (terminal_result_.has_value() || !staged_messages_.empty())
    {
        return current_result();
    }

    QueueEntry entry;
    for (;;)
    {
        bool dequeued = false;
        if (!deadline.has_value())
        {
            queue_.wait_dequeue(entry);
            dequeued = true;
        }
        else
        {
            const auto now = Clock::now();
            if (now >= deadline.value())
            {
                dequeued = queue_.try_dequeue(entry);
                if (!dequeued)
                {
                    return BackgroundThreadResult{.event = Event::DeadlineExpired};
                }
            }
            else
            {
                auto remaining =
                    std::chrono::duration_cast<std::chrono::microseconds>(deadline.value() - now);
                if (remaining.count() == 0)
                {
                    remaining = std::chrono::microseconds{1};
                }
                dequeued = queue_.wait_dequeue_timed(entry, remaining);
                if (!dequeued)
                {
                    continue;
                }
            }
        }

        if (dequeued)
        {
            observe(std::move(*entry));
            collect_available();
            return current_result();
        }
    }
}

InboundBatch InboundMessageQueue::dequeue_available()
{
    collect_available();
    InboundBatch messages;
    messages.swap(staged_messages_);
    return messages;
}

void InboundMessageQueue::observe(EntryValue&& entry)
{
    if (std::holds_alternative<InboundMessage>(entry))
    {
        staged_messages_.emplace_back(std::move(std::get<InboundMessage>(entry)));
        return;
    }

    auto& result = std::get<std::unique_ptr<BackgroundThreadResult>>(entry);
    if (result != nullptr && !terminal_result_.has_value())
    {
        terminal_result_.emplace(std::move(*result));
    }
}

void InboundMessageQueue::collect_available()
{
    QueueEntry entry;
    while (queue_.try_dequeue(entry))
    {
        observe(std::move(*entry));
        entry.reset();
    }
}

BackgroundThreadResult InboundMessageQueue::current_result() const
{
    if (terminal_result_.has_value())
    {
        return terminal_result_.value();
    }
    return BackgroundThreadResult{.event = Event::InboundAvailable};
}

} // namespace exasol::udf::v2::internal
