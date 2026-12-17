#include <exasol/udf/v2/blocking_queue.hpp>
#include <exasol/udf/v2/internal/blocking_queue_facade.hpp>

#include <chrono>
#include <memory>
#include <utility>

namespace exasol::udf::v2::internal
{

namespace
{

    class BlockingReaderWriterQueueFacade final : public InboundQueueFacade
    {
    public:
        [[nodiscard]] bool enqueue(InboundQueueEntry&& entry) override
        {
            return queue_.enqueue(std::move(entry));
        }

        [[nodiscard]] bool try_dequeue(InboundQueueEntry& entry) override
        {
            return queue_.try_dequeue(entry);
        }

        void wait_dequeue(InboundQueueEntry& entry) override
        {
            queue_.wait_dequeue(entry);
        }

        [[nodiscard]] bool wait_dequeue_timed(InboundQueueEntry& entry,
                                              const std::chrono::microseconds timeout) override
        {
            return queue_.wait_dequeue_timed(entry, timeout);
        }

    private:
        BlockingReaderWriterQueue<InboundQueueEntry> queue_;
    };

} // namespace

std::unique_ptr<InboundQueueFacade> create_blocking_queue_facade()
{
    return std::make_unique<BlockingReaderWriterQueueFacade>();
}

} // namespace exasol::udf::v2::internal
