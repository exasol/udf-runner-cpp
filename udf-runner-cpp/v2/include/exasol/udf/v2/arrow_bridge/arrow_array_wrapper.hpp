#pragma once

#include <exasol/udf/v2/arrow_bridge/message_buffer_releaser.hpp>

#include <arrow/c/abi.h>

#include <memory>

namespace exasol::udf::v2::arrow_bridge
{
class ArrowArrayAccess;
} // namespace exasol::udf::v2::arrow_bridge

namespace exasol::udf::v2::interface
{

/// Owns an Arrow C array and retains its dedicated allocator through release.
class ArrowArrayWrapper
{
public:
    ArrowArrayWrapper() = default;
    explicit ArrowArrayWrapper(ArrowArray&& array,
                               std::shared_ptr<MessageBufferReleaser> releaser = {});
    ArrowArrayWrapper(const ArrowArrayWrapper&)            = delete;
    ArrowArrayWrapper& operator=(const ArrowArrayWrapper&) = delete;
    ArrowArrayWrapper(ArrowArrayWrapper&& other) noexcept;
    ArrowArrayWrapper& operator=(ArrowArrayWrapper&& other) noexcept;
    ~ArrowArrayWrapper();

private:
    friend class arrow_bridge::ArrowArrayAccess;
    ArrowArray* array() noexcept
    {
        return &array_;
    }
    std::shared_ptr<MessageBufferReleaser> take_releaser() && noexcept;
    void attach_releaser(std::shared_ptr<MessageBufferReleaser> releaser) noexcept;
    void release() noexcept;

    std::shared_ptr<MessageBufferReleaser> releaser_;
    ArrowArray array_{};
};

} // namespace exasol::udf::v2::interface
