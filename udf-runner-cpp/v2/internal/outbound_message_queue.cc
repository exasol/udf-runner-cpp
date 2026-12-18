#include <exasol/udf/v2/internal/outbound_message_queue.hpp>

#include <exasol/udf/v2/linux_waitable_queue.hpp>

#include <memory>
#include <utility>

namespace exasol::udf::v2::internal
{

std::unique_ptr<OutboundMessageQueueInterface> make_linux_outbound_message_queue()
{
    using Storage = SpscQueue<OutboundQueueEntry>;
    auto queue    = make_waitable_spsc_queue<OutboundQueueEntry>();
    return std::make_unique<OutboundMessageQueueImpl<Storage>>(std::move(queue));
}

} // namespace exasol::udf::v2::internal
