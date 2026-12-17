#include <exasol/udf/v2/arrow_bridge/record_batch_access.hpp>

namespace exasol::udf::v2::arrow_bridge
{

const arrow::RecordBatch& RecordBatchAccess::record_batch(const RecordBatchWrapper& owner) noexcept
{
    return *owner.batch_;
}

} // namespace exasol::udf::v2::arrow_bridge
