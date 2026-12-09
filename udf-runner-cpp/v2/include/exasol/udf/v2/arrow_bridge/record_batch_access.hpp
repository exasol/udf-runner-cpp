#pragma once

#include <exasol/udf/v2/arrow_bridge/record_batch_wrapper.hpp>

namespace exasol::udf::v2::arrow_bridge
{

class RecordBatchAccess
{
public:
    /// The wrapper must outlive the returned reference and all views into the batch.
    [[nodiscard]] static const arrow::RecordBatch& record_batch(
        const RecordBatchWrapper& owner) noexcept;
};

} // namespace exasol::udf::v2::arrow_bridge
