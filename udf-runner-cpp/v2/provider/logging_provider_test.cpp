#include <exasol/udf/v2/provider/logging_provider.h>

#include <gtest/gtest.h>

#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace
{

using exasol::udf::v2::provider::logging::LogFilter;
using exasol::udf::v2::provider::logging::LogLevel;
using exasol::udf::v2::provider::logging::LoggingProvider;

TEST(LoggingProviderAsyncTest, DrainsRecordsBeforeDestructionReturns)
{
    testing::internal::CaptureStderr();
    {
        LoggingProvider provider(LogFilter{LogLevel::Debug});
        provider.debug() << "received frame\n";
    }

    EXPECT_EQ(testing::internal::GetCapturedStderr(), "[DEBUG] received frame\n");
}

TEST(LoggingProviderAsyncTest, ReturnsStableStreamPerSeverityOnOneThread)
{
    LoggingProvider provider(LogFilter{LogLevel::Debug});

    EXPECT_EQ(&provider.debug(), &provider.debug());
    EXPECT_NE(&provider.debug(), &provider.notice());
}

TEST(LoggingProviderAsyncTest, EmitsCompleteRecordsFromConcurrentProducers)
{
    constexpr int producer_count = 8;

    testing::internal::CaptureStderr();
    {
        LoggingProvider provider(LogFilter{LogLevel::Debug});
        std::vector<std::thread> producers;
        producers.reserve(producer_count);
        for (int producer = 0; producer < producer_count; ++producer)
        {
            producers.emplace_back([&provider, producer] {
                provider.debug() << "producer-" << producer << '\n';
            });
        }
        for (std::thread& producer : producers)
        {
            producer.join();
        }
    }
    const std::string output = testing::internal::GetCapturedStderr();

    for (int producer = 0; producer < producer_count; ++producer)
    {
        EXPECT_NE(output.find("producer-" + std::to_string(producer) + '\n'),
                  std::string::npos);
    }
}

TEST(LoggingProviderAsyncTest, FlushesPendingTextWhenProducerThreadExits)
{
    testing::internal::CaptureStderr();
    {
        LoggingProvider provider(LogFilter{LogLevel::Debug});
        std::thread producer([&provider] { provider.debug() << "unfinished"; });
        producer.join();
    }

    EXPECT_EQ(testing::internal::GetCapturedStderr(), "[DEBUG] unfinished\n");
}

} // namespace
