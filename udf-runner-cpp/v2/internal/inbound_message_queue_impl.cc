#include <exasol/udf/v2/assert.hpp>
#include <exasol/udf/v2/internal/blocking_queue_facade.hpp>
#include <exasol/udf/v2/internal/inbound_message_queue_impl.hpp>
#include <exasol/udf/v2/utils/log_utils.h>

#include <chrono>
#include <memory>
#include <new>
#include <source_location>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace exasol::udf::v2::internal
{

InboundMessageQueueImpl::InboundMessageQueueImpl(
    provider::logging::LoggingProviderIf& logging_provider, NowFunction now)
    : InboundMessageQueueImpl(logging_provider, create_blocking_queue_facade(), std::move(now))
{
}

InboundMessageQueueImpl::InboundMessageQueueImpl(
    provider::logging::LoggingProviderIf& logging_provider,
    std::unique_ptr<InboundQueueFacade> queue_facade,
    NowFunction now)
    : queue_facade_(std::move(queue_facade)),
      logging_provider_(logging_provider),
      now_(std::move(now))
{
    if (!queue_facade_)
    {
        throw std::invalid_argument("InboundMessageQueueImpl requires a queue facade");
    }
}

void InboundMessageQueueImpl::enqueue(InboundMessage&& message)
{
    const auto code_location = std::source_location::current();
    utils::logging::FunctionTraceLog trace(logging_provider_, code_location);
    utils::logging::log_trace_lazy_if_enabled(
        logging_provider_,
        [&message] {
            const auto* message_type =
                message.index() == 0 ? "CallMessageView" : "ControlMessageView";
            return std::string{"Parameter messageType="} + message_type;
        },
        code_location);

    if (auto entry = std::make_unique<EntryValue>(std::in_place_index<0>, std::move(message));
        !queue_facade_->enqueue(std::move(entry)))
    {
        throw std::bad_alloc{};
    }

    utils::logging::log_trace_lazy_if_enabled(
        logging_provider_, [] { return std::string{"Result enqueued=true"}; }, code_location);
}

void InboundMessageQueueImpl::enqueue(const BackgroundThreadResult& result)
{
    EXASOL_UDF_ASSERT(result.event == Event::ShutdownRequested);
    if (auto entry = std::make_unique<EntryValue>(std::in_place_index<1>, result);
        !queue_facade_->enqueue(std::move(entry)))
    {
        throw std::bad_alloc{};
    }
}

BackgroundThreadResult InboundMessageQueueImpl::wait_until(
    const std::optional<Clock::time_point> deadline)
{
    if (terminal_result_.has_value())
    {
        return current_result();
    }

    if (!staged_messages_.empty())
    {
        collect_available();
        return current_result();
    }

    QueueEntry entry;
    if (!dequeue_until(deadline, entry))
    {
        return BackgroundThreadResult{.event = Event::DeadlineExpired};
    }

    observe(std::move(*entry));
    collect_available();
    return current_result();
}

InboundBatch InboundMessageQueueImpl::dequeue_available()
{
    collect_available();
    InboundBatch messages;
    messages.swap(staged_messages_);
    return messages;
}

void InboundMessageQueueImpl::observe(EntryValue&& entry)
{
    if (std::holds_alternative<InboundMessage>(entry))
    {
        if (terminal_result_.has_value())
        {
            utils::logging::log_warning(
                logging_provider_,
                "Ignoring inbound message because a terminal result is already latched.",
                std::source_location::current());
            return;
        }
        staged_messages_.emplace_back(std::move(std::get<InboundMessage>(entry)));
        return;
    }

    auto& result = std::get<BackgroundThreadResult>(entry);
    if (!terminal_result_.has_value())
    {
        terminal_result_.emplace(std::move(result));
    }
    else
    {
        utils::logging::log_warning(
            logging_provider_,
            "Ignoring additional terminal result because one is already latched.",
            std::source_location::current());
    }
}

bool InboundMessageQueueImpl::dequeue_until(const std::optional<Clock::time_point> deadline,
                                            QueueEntry& entry)
{
    if (!deadline.has_value())
    {
        queue_facade_->wait_dequeue(entry);
        return true;
    }

    for (;;)
    {
        const auto now = now_();
        if (now >= deadline.value())
        {
            return queue_facade_->try_dequeue(entry);
        }

        auto remaining =
            std::chrono::duration_cast<std::chrono::microseconds>(deadline.value() - now);
        if (remaining.count() == 0)
        {
            remaining = std::chrono::microseconds{1};
        }
        if (queue_facade_->wait_dequeue_timed(entry, remaining))
        {
            return true;
        }
    }
}

void InboundMessageQueueImpl::collect_available()
{
    QueueEntry entry;
    while (queue_facade_->try_dequeue(entry))
    {
        observe(std::move(*entry));
        entry.reset();
    }
}

BackgroundThreadResult InboundMessageQueueImpl::current_result() const
{
    if (terminal_result_.has_value())
    {
        return terminal_result_.value();
    }
    return BackgroundThreadResult{.event = Event::InboundAvailable};
}

} // namespace exasol::udf::v2::internal
