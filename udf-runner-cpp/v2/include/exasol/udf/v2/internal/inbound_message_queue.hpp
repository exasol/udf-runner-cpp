#pragma once

#include <exasol/udf/v2/blocking_queue.hpp>
#include <exasol/udf/v2/internal/background_thread_interface.hpp>
#include <exasol/udf/v2/provider/logging_provider.h>

#include <chrono>
#include <memory>
#include <optional>
#include <variant>

namespace exasol::udf::v2::internal
{

/// Single-producer, single-consumer queue for messages and terminal outcomes
/// received by a context's background I/O component.
class InboundMessageQueue final
{
public:
    explicit InboundMessageQueue(provider::logging::LoggingProviderIf& logging_provider);
    ~InboundMessageQueue() = default;

    InboundMessageQueue(const InboundMessageQueue&)            = delete;
    InboundMessageQueue& operator=(const InboundMessageQueue&) = delete;
    InboundMessageQueue(InboundMessageQueue&&)                 = delete;
    InboundMessageQueue& operator=(InboundMessageQueue&&)      = delete;

    /// Enqueues a verified message. Ownership transfers only on success.
    [[nodiscard]] bool enqueue(InboundMessage& message);

    /// Enqueues a terminal outcome. The event must be ShutdownRequested.
    [[nodiscard]] bool enqueue(const BackgroundThreadResult& result);

    /// Waits for messages or a terminal outcome until an optional deadline.
    [[nodiscard]] BackgroundThreadResult wait_until(
        std::optional<std::chrono::steady_clock::time_point> deadline);

    /// Returns staged and currently available messages in queue order.
    [[nodiscard]] InboundBatch dequeue_available();

private:
    using EntryValue = std::variant<InboundMessage, BackgroundThreadResult>;
    using QueueEntry = std::shared_ptr<EntryValue>;
    using Clock      = std::chrono::steady_clock;

    [[nodiscard]] bool dequeue_until(std::optional<Clock::time_point> deadline, QueueEntry& entry);
    void observe(EntryValue&& entry);
    void collect_available();
    [[nodiscard]] BackgroundThreadResult current_result() const;

    BlockingReaderWriterQueue<QueueEntry> queue_;
    provider::logging::LoggingProviderIf& logging_provider_;
    InboundBatch staged_messages_;
    std::optional<BackgroundThreadResult> terminal_result_;
};

} // namespace exasol::udf::v2::internal
