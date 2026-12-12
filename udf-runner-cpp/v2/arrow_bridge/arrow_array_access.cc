#include <exasol/udf/v2/arrow_bridge/arrow_array_access.hpp>

#include <exasol/udf/v2/assert.hpp>

#include <utility>

namespace exasol::udf::v2::arrow_bridge
{

ArrowArray* ArrowArrayAccess::array(interface::ArrowArrayWrapper& owner) noexcept
{
    return owner.array();
}

std::shared_ptr<interface::MessageBufferReleaser> ArrowArrayAccess::take_releaser(
    interface::ArrowArrayWrapper&& owner) noexcept
{
    EXASOL_UDF_ASSERT(owner.array()->release == nullptr);
    return std::move(owner).take_releaser();
}

void ArrowArrayAccess::attach_releaser(
    interface::ArrowArrayWrapper& owner,
    std::shared_ptr<interface::MessageBufferReleaser> releaser) noexcept
{
    owner.attach_releaser(std::move(releaser));
}

} // namespace exasol::udf::v2::arrow_bridge
