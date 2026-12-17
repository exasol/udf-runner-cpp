#pragma once

#include <exasol/udf/v2/internal/inbound_queue_facade.hpp>

#include <memory>

namespace exasol::udf::v2::internal
{

/// Creates the production facade backed by BlockingReaderWriterQueue.
[[nodiscard]] std::unique_ptr<InboundQueueFacade> create_blocking_queue_facade();

} // namespace exasol::udf::v2::internal
