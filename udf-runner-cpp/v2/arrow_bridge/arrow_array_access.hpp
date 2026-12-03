#pragma once

#include <exasol/udf/v2/arrow_bridge/arrow_array_wrapper.hpp>

namespace exasol::udf::v2::arrow_bridge
{

// Keep ArrowArrayWrapper's friend limited to this C-data accessor. Making the
// import/export functions friends would expose Apache Arrow C++ types in its header.
class ArrowArrayAccess
{
public:
    static ArrowArray* array(interface::ArrowArrayWrapper& owner) noexcept;
    static std::shared_ptr<interface::MessageBufferReleaser> take_releaser(
        interface::ArrowArrayWrapper&& owner) noexcept;
    static void attach_releaser(interface::ArrowArrayWrapper& owner,
                                std::shared_ptr<interface::MessageBufferReleaser> releaser) noexcept;
};

} // namespace exasol::udf::v2::arrow_bridge
