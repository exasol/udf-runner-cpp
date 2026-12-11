#include <exasol/udf/v2/arrow_bridge/arrow_array_wrapper.hpp>

#include <utility>

namespace exasol::udf::v2::interface
{

ArrowArrayWrapper::ArrowArrayWrapper(ArrowArray&& array,
                                     std::shared_ptr<MessageBufferReleaser> releaser)
    : releaser_(std::move(releaser)), array_(array)
{
    array.release = nullptr;
}

ArrowArrayWrapper::ArrowArrayWrapper(ArrowArrayWrapper&& other) noexcept
    : releaser_(std::move(other.releaser_)), array_(other.array_)
{
    other.array_.release = nullptr;
}

ArrowArrayWrapper& ArrowArrayWrapper::operator=(ArrowArrayWrapper&& other) noexcept
{
    if (this != &other)
    {
        release();
        releaser_            = std::move(other.releaser_);
        array_               = other.array_;
        other.array_.release = nullptr;
    }
    return *this;
}

ArrowArrayWrapper::~ArrowArrayWrapper()
{
    release();
}

void ArrowArrayWrapper::release() noexcept
{
    if (array_.release != nullptr)
    {
        array_.release(&array_);
        array_.release = nullptr;
    }
    releaser_.reset();
}

std::shared_ptr<MessageBufferReleaser> ArrowArrayWrapper::take_releaser() && noexcept
{
    return std::move(releaser_);
}

void ArrowArrayWrapper::attach_releaser(std::shared_ptr<MessageBufferReleaser> releaser) noexcept
{
    releaser_ = std::move(releaser);
}

} // namespace exasol::udf::v2::interface
