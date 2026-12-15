#include "provider/logging_stream_buffer.hpp"

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using exasol::udf::v2::provider::logging::LogRecord;
using exasol::udf::v2::provider::logging::LogRecordSink;
using exasol::udf::v2::provider::logging::LogSeverity;
using exasol::udf::v2::provider::logging::QueueStreamBuf;

constexpr std::size_t kMaxInputSize = 4096;

class RecordingLogRecordSink final : public LogRecordSink
{
public:
    [[nodiscard]] bool enqueue(LogRecord record) override
    {
        this->records.push_back(std::move(record));
        return true;
    }

    std::vector<LogRecord> records;
};

std::vector<std::string> expected_records(const std::string_view input)
{
    std::vector<std::string> records;
    std::string pending;
    for (const char character : input)
    {
        if (character == '\n')
        {
            if (!pending.empty())
            {
                records.push_back(std::move(pending));
                pending.clear();
            }
        }
        else
        {
            pending += character;
        }
    }
    if (!pending.empty())
    {
        records.push_back(std::move(pending));
    }
    return records;
}

[[noreturn]] void fuzz_failure()
{
    __builtin_trap();
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* const data, const std::size_t size)
{
    if (size == 0 || size > kMaxInputSize)
    {
        return 0;
    }

    const std::span<const std::byte> input{reinterpret_cast<const std::byte*>(data), size};
    const std::span<const std::byte> payload_bytes = input.subspan(1);
    std::string payload;
    payload.reserve(payload_bytes.size());
    for (const std::byte byte : payload_bytes)
    {
        payload.push_back(static_cast<char>(std::to_integer<unsigned char>(byte)));
    }
    RecordingLogRecordSink sink;
    {
        QueueStreamBuf buffer(sink, LogSeverity::Debug);
        std::ostream stream(&buffer);
        if ((std::to_integer<unsigned int>(input.front()) & 1U) == 0U)
        {
            stream.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        }
        else
        {
            for (const char character : payload)
            {
                stream.put(character);
            }
        }
    }

    const std::vector<std::string> expected = expected_records(payload);
    if (sink.records.size() != expected.size())
    {
        fuzz_failure();
    }
    for (std::size_t index = 0; index < expected.size(); ++index)
    {
        if (sink.records[index].severity != LogSeverity::Debug ||
            sink.records[index].text != expected[index])
        {
            fuzz_failure();
        }
    }
    return 0;
}
