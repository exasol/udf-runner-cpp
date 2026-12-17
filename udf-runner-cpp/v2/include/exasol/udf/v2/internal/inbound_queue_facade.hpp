#pragma once

#include <exasol/udf/v2/internal/background_thread_interface.hpp>

#include <chrono>
#include <memory>
#include <variant>

namespace exasol::udf::v2::internal
{

using InboundQueueEntryValue = std::variant<InboundMessage, BackgroundThreadResult>;
using InboundQueueEntry      = std::unique_ptr<InboundQueueEntryValue>;

/// Injectable storage facade used by InboundMessageQueueImpl.
class InboundQueueFacade
{
public:
    virtual ~InboundQueueFacade() = default;

    InboundQueueFacade(const InboundQueueFacade&)            = delete;
    InboundQueueFacade& operator=(const InboundQueueFacade&) = delete;
    InboundQueueFacade(InboundQueueFacade&&)                 = delete;
    InboundQueueFacade& operator=(InboundQueueFacade&&)      = delete;

    /// Tries to enqueue an entry. Returns false if storage cannot be allocated.
    [[nodiscard]] virtual bool enqueue(InboundQueueEntry&& entry) = 0;

    /// Removes an entry without waiting.
    [[nodiscard]] virtual bool try_dequeue(InboundQueueEntry& entry) = 0;

    /// Waits until an entry is available.
    virtual void wait_dequeue(InboundQueueEntry& entry) = 0;

    /// Waits until an entry is available or the timeout expires.
    [[nodiscard]] virtual bool wait_dequeue_timed(InboundQueueEntry& entry,
                                                  std::chrono::microseconds timeout) = 0;

protected:
    InboundQueueFacade() = default;
};

} // namespace exasol::udf::v2::internal
