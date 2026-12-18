#pragma once

#include <exasol/udf/v2/internal/background_thread_interface.hpp>
#include <exasol/udf/v2/waitable_queue.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <variant>

namespace exasol::udf::v2::internal
{

/// A queue entry keeps a complete batch together until the queue accepts it.
using OutboundQueueEntry = std::variant<OutboundMessage, OutboundBatch>;

/// The outbound queue boundary used by an EventLoop.
class OutboundMessageQueueInterface
{
public:
    virtual ~OutboundMessageQueueInterface() = default;

    OutboundMessageQueueInterface(const OutboundMessageQueueInterface&)            = delete;
    OutboundMessageQueueInterface& operator=(const OutboundMessageQueueInterface&) = delete;
    OutboundMessageQueueInterface(OutboundMessageQueueInterface&&)                 = delete;
    OutboundMessageQueueInterface& operator=(OutboundMessageQueueInterface&&)      = delete;

    /// Descriptor that becomes readable when outbound entries are available.
    [[nodiscard]] virtual int native_handle() const noexcept = 0;

    /// Drains notifications. The count is not the number of messages in the
    /// queue.
    [[nodiscard]] virtual std::uint64_t drain_notifications() = 0;

    /// Enqueues one message. Returns false without modifying `message` if
    /// storage rejects it. Throws NotificationFailureAfterEnqueue if storage
    /// accepts the message but eventfd notification fails; ownership is
    /// transferred in that case.
    virtual bool enqueue_outbound_message(OutboundMessage& message) = 0;

    /// Enqueues a whole batch as one FIFO entry. Returns false without modifying
    /// `messages` if storage rejects it. Throws NotificationFailureAfterEnqueue
    /// if storage accepts the batch but eventfd notification fails; ownership is
    /// transferred in that case. An empty batch succeeds without adding an entry.
    virtual bool enqueue_outbound_messages(OutboundBatch& messages) = 0;

    /// Dequeues one message, flattening accepted batches in their original order.
    [[nodiscard]] virtual bool try_dequeue_outbound_message(OutboundMessage& message) = 0;

protected:
    OutboundMessageQueueInterface() = default;
};

/// Waitable outbound queue over a single-producer, single-consumer queue
/// backend. `Queue` stores `OutboundQueueEntry` values.
template <typename Queue>
class OutboundMessageQueueImpl final : public OutboundMessageQueueInterface
{
public:
    explicit OutboundMessageQueueImpl(WaitableQueue<Queue> queue) : queue_(std::move(queue))
    {
    }

    [[nodiscard]] int native_handle() const noexcept override
    {
        return queue_.native_handle();
    }

    [[nodiscard]] std::uint64_t drain_notifications() override
    {
        return queue_.drain_notifications();
    }

    bool enqueue_outbound_message(OutboundMessage& message) override
    {
        OutboundQueueEntry entry{std::in_place_type<OutboundMessage>, std::move(message)};
        if (queue_.enqueue(std::move(entry)))
        {
            return true;
        }
        message = std::move(std::get<OutboundMessage>(entry));
        return false;
    }

    bool enqueue_outbound_messages(OutboundBatch& messages) override
    {
        if (messages.empty())
        {
            return true;
        }

        OutboundQueueEntry entry{std::in_place_type<OutboundBatch>, std::move(messages)};
        if (queue_.enqueue(std::move(entry)))
        {
            return true;
        }
        messages = std::move(std::get<OutboundBatch>(entry));
        return false;
    }

    [[nodiscard]] bool try_dequeue_outbound_message(OutboundMessage& message) override
    {
        if (dequeue_pending_batch_message(message))
        {
            return true;
        }

        OutboundQueueEntry entry;
        while (queue_.try_dequeue(entry))
        {
            if (auto* single_message = std::get_if<OutboundMessage>(&entry))
            {
                message = std::move(*single_message);
                return true;
            }

            pending_batch_       = std::move(std::get<OutboundBatch>(entry));
            pending_batch_index_ = 0;
            if (dequeue_pending_batch_message(message))
            {
                return true;
            }
        }
        return false;
    }

private:
    [[nodiscard]] bool dequeue_pending_batch_message(OutboundMessage& message)
    {
        if (pending_batch_index_ >= pending_batch_.size())
        {
            // Release the backing allocation; clear() would retain its capacity.
            OutboundBatch{}.swap(pending_batch_);
            pending_batch_index_ = 0;
            return false;
        }

        message = std::move(pending_batch_[pending_batch_index_++]);
        if (pending_batch_index_ == pending_batch_.size())
        {
            // Release the backing allocation; clear() would retain its capacity.
            OutboundBatch{}.swap(pending_batch_);
            pending_batch_index_ = 0;
        }
        return true;
    }

    WaitableQueue<Queue> queue_;
    OutboundBatch pending_batch_;
    std::size_t pending_batch_index_{};
};

/// Creates the production outbound queue backed by Moodycamel's SPSC queue and
/// Linux eventfd notifications.
[[nodiscard]] std::unique_ptr<OutboundMessageQueueInterface> make_linux_outbound_message_queue();

} // namespace exasol::udf::v2::internal
