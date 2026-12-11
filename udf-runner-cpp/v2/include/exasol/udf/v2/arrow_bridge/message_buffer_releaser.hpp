#pragma once

#include <cstdint>

namespace exasol::udf::v2::interface
{

class MessageBufferReleaser
{
public:
    MessageBufferReleaser()                                        = default;
    MessageBufferReleaser(const MessageBufferReleaser&)            = delete;
    MessageBufferReleaser& operator=(const MessageBufferReleaser&) = delete;
    MessageBufferReleaser(MessageBufferReleaser&&)                 = delete;
    MessageBufferReleaser& operator=(MessageBufferReleaser&&)      = delete;
    virtual ~MessageBufferReleaser()                               = default;

    // Matches arrow::MemoryPool::Free so one allocator override serves both interfaces.
    // NOLINTNEXTLINE(readability-identifier-naming)
    virtual void Free(std::uint8_t* buffer, std::int64_t size, std::int64_t alignment) = 0;
};

} // namespace exasol::udf::v2::interface
