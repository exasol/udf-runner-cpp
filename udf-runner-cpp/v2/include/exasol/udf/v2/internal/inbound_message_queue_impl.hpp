#pragma once

#include <exasol/udf/v2/internal/background_thread_interface.hpp>
#include <exasol/udf/v2/internal/inbound_queue_facade.hpp>
#include <exasol/udf/v2/internal/inbound_message_queue_interface.hpp>
#include <exasol/udf/v2/provider/logging_provider.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

namespace exasol::udf::v2::internal
{

/// Single-producer, single-consumer queue for messages and terminal outcomes
/// received by a context's background I/O component.
class InboundMessageQueueImpl final : public InboundMessageQueueInterface
{
public:
    using NowFunction = std::function<std::chrono::steady_clock::time_point()>;

    explicit InboundMessageQueueImpl(
        provider::logging::LoggingProviderIf& logging_provider,
        NowFunction now = [] { return std::chrono::steady_clock::now(); });
    /// Creates an implementation using the supplied queue-storage facade.
    /// @throws std::invalid_argument if the facade is null.
    InboundMessageQueueImpl(
        provider::logging::LoggingProviderIf& logging_provider,
        std::unique_ptr<InboundQueueFacade> queue_facade,
        NowFunction now = [] { return std::chrono::steady_clock::now(); });
    ~InboundMessageQueueImpl() override = default;

    InboundMessageQueueImpl(const InboundMessageQueueImpl&)            = delete;
    InboundMessageQueueImpl& operator=(const InboundMessageQueueImpl&) = delete;
    InboundMessageQueueImpl(InboundMessageQueueImpl&&)                 = delete;
    InboundMessageQueueImpl& operator=(InboundMessageQueueImpl&&)      = delete;

    /// Enqueues a verified message by taking ownership of it.
    /// @throws std::bad_alloc if allocating the entry or queue storage fails.
    void enqueue(InboundMessage&& message) override;

    /// Enqueues a terminal outcome. The event must be ShutdownRequested.
    /// @throws std::bad_alloc if allocating the entry or queue storage fails.
    void enqueue(const BackgroundThreadResult& result) override;

    /// Waits for messages or a terminal outcome until an optional deadline.
    [[nodiscard]] BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline) override;

    /// Returns staged and currently available messages in queue order.
    [[nodiscard]] InboundBatch dequeue_available() override;

private:
    using EntryValue = InboundQueueEntryValue;
    using QueueEntry = InboundQueueEntry;
    using Clock      = std::chrono::steady_clock;

    [[nodiscard]] bool dequeue_until(std::optional<Clock::time_point> deadline, QueueEntry& entry);
    void observe(EntryValue&& entry);
    void collect_available();
    [[nodiscard]] BackgroundThreadResult current_result() const;

    std::unique_ptr<InboundQueueFacade> queue_facade_;
    provider::logging::LoggingProviderIf& logging_provider_;
    NowFunction now_;
    InboundBatch staged_messages_;
    std::optional<BackgroundThreadResult> terminal_result_;
};

} // namespace exasol::udf::v2::internal
