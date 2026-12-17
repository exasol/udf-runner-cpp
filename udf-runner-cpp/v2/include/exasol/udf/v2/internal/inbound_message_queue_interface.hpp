#pragma once

#include <exasol/udf/v2/internal/background_thread_interface.hpp>

#include <chrono>
#include <optional>

namespace exasol::udf::v2::internal
{

/// Injectable boundary for transferring inbound messages and terminal outcomes.
class InboundMessageQueueInterface
{
public:
    virtual ~InboundMessageQueueInterface()                                      = default;
    InboundMessageQueueInterface(const InboundMessageQueueInterface&)            = delete;
    InboundMessageQueueInterface& operator=(const InboundMessageQueueInterface&) = delete;
    InboundMessageQueueInterface(InboundMessageQueueInterface&&)                 = delete;
    InboundMessageQueueInterface& operator=(InboundMessageQueueInterface&&)      = delete;

    /// Enqueues a verified message by taking ownership of it.
    /// @throws std::bad_alloc if allocating the entry or queue storage fails.
    virtual void enqueue(InboundMessage&& message) = 0;

    /// Enqueues a terminal outcome. The event must be ShutdownRequested.
    /// @throws std::bad_alloc if allocating the entry or queue storage fails.
    virtual void enqueue(const BackgroundThreadResult& result) = 0;

    /// Waits for messages or a terminal outcome until an optional deadline.
    [[nodiscard]] virtual BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline) = 0;

    /// Returns staged and currently available messages in queue order.
    [[nodiscard]] virtual InboundBatch dequeue_available() = 0;

protected:
    InboundMessageQueueInterface() = default;
};

} // namespace exasol::udf::v2::internal
