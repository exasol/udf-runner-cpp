#pragma once

#include <exasol/udf/v2/arrow_bridge/record_batch_wrapper.hpp>

namespace exasol::udf::v2::arrow_bridge
{

class RecordBatchAccess
{
public:
    /// The wrapper must not be destroyed while the returned reference is in use.
    [[nodiscard]] static const arrow::RecordBatch& record_batch(
        const RecordBatchWrapper& owner) noexcept;
};

} // namespace exasol::udf::v2::arrow_bridge
