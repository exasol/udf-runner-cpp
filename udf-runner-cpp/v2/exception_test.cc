#include <array>
#include <cstdlib>
#include <exception>
#include <source_location>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

#include <exasol/udf/v2/assert.hpp>
#include <exasol/udf/v2/exception.hpp>

#include "internal/assert_test_support.hpp"

#include <gtest/gtest.h>

namespace
{

struct AssertionTermination : std::exception
{
};

[[noreturn]] void throw_assertion_termination()
{
    throw AssertionTermination{};
}

[[noreturn]] void throw_assertion_check_failure(const char* expression,
                                                const std::source_location location)
{
    EXPECT_STREQ(expression, "false");
    EXPECT_EQ(location.file_name(), std::string_view(__FILE__));
    throw AssertionTermination{};
}

#ifndef NDEBUG
[[noreturn]] void trigger_assertion()
{
    EXASOL_UDF_ASSERT(false);
    std::_Exit(EXIT_FAILURE);
}
#endif

[[noreturn]] void trigger_always_assertion()
{
    EXASOL_UDF_ASSERT_ALWAYS(false);
    std::_Exit(EXIT_FAILURE);
}

void trigger_successful_assertion()
{
    EXASOL_UDF_ASSERT(true);
}

void trigger_successful_always_assertion()
{
    EXASOL_UDF_ASSERT_ALWAYS(true);
}

template <typename Trigger>
void expect_assertion_aborts_and_prints_stacktrace(Trigger trigger,
                                                   const std::string_view expression,
                                                   const std::string_view function_name)
{
    std::array<int, 2> output_pipe{};
    const int pipe_result = ::pipe(output_pipe.data());
    ASSERT_EQ(pipe_result, 0);

    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        ::close(output_pipe[0]);
        if (const int dup2_result = ::dup2(output_pipe[1], STDERR_FILENO); dup2_result < 0)
        {
            std::_Exit(EXIT_FAILURE);
        }
        ::close(output_pipe[1]);
        trigger();
        std::_Exit(EXIT_FAILURE);
    }

    ::close(output_pipe[1]);
    std::string output;
    std::array<char, 4096> buffer{};
    ssize_t bytes_read = 0;
    while ((bytes_read = ::read(output_pipe[0], buffer.data(), buffer.size())) > 0)
    {
        output.append(buffer.data(), static_cast<std::size_t>(bytes_read));
    }
    ::close(output_pipe[0]);
    ASSERT_GE(bytes_read, 0);

    int status              = 0;
    const pid_t wait_result = ::waitpid(child, &status, 0);
    ASSERT_EQ(wait_result, child);
    ASSERT_TRUE(WIFSIGNALED(status));
    EXPECT_EQ(WTERMSIG(status), SIGABRT);
    EXPECT_FALSE(output.empty());
    EXPECT_NE(output.find("Assertion failed: " + std::string(expression)), std::string::npos);
    EXPECT_NE(output.find("  #0 "), std::string::npos);
    EXPECT_NE(output.find(function_name), std::string::npos);
}

TEST(ExceptionTest, CapturesMessageLocationAndStacktrace)
{
    const exasol::udf::v2::Exception error("example message");
    EXPECT_STREQ(error.what(), "example message");
    EXPECT_FALSE(error.stacktrace().empty());
    EXPECT_EQ(error.location().file_name(), std::string_view(__FILE__));
}

TEST(ExceptionTest, FormatsStacktraceEntries)
{
    EXPECT_EQ(exasol::udf::v2::detail::format_stacktrace_entry(1, "function", "", 0),
              "  #1 function\n");
    EXPECT_EQ(exasol::udf::v2::detail::format_stacktrace_entry(2, "function", "source.cc", 42),
              "  #2 function (source.cc:42)\n");
}

TEST(ExceptionTest, FormatsAssertionFailure)
{
    const exasol::udf::v2::Exception error("example message");
    const std::string output = exasol::udf::v2::detail::format_assertion_failure(error);

    EXPECT_NE(output.find(__FILE__), std::string::npos);
    EXPECT_NE(output.find("example message"), std::string::npos);
    EXPECT_NE(output.find("  #0 "), std::string::npos);
}

TEST(ExceptionTest, ReportsAssertionFailureBeforeTermination)
{
    bool termination_called = false;
    const auto terminator   = [&termination_called] {
        termination_called = true;
        throw_assertion_termination();
    };

    EXPECT_THROW(exasol::udf::v2::detail::assertion_failure(
                     "false", std::source_location::current(), terminator),
                 AssertionTermination);
    EXPECT_TRUE(termination_called);
}

TEST(ExceptionTest, AssertionCheckRunsFailureHandlerOnlyForFalseCondition)
{
    EXPECT_NO_THROW(exasol::udf::v2::detail::assertion_check(
        true, "true", std::source_location::current(), &throw_assertion_check_failure));
    EXPECT_THROW(
        exasol::udf::v2::detail::assertion_check(false, "false", std::source_location::current(),
                                                 &throw_assertion_check_failure),
        AssertionTermination);
}

TEST(ExceptionTest, AssertionSucceedsForTrueCondition)
{
    EXPECT_NO_THROW(trigger_successful_assertion());
}

TEST(ExceptionTest, AlwaysAssertionSucceedsForTrueCondition)
{
    EXPECT_NO_THROW(trigger_successful_always_assertion());
}

TEST(ExceptionTest, AssertionConditionEvaluationDependsOnNdebug)
{
    int condition_evaluations = 0;
    EXASOL_UDF_ASSERT(++condition_evaluations > 0);
#ifdef NDEBUG
    EXPECT_EQ(condition_evaluations, 0);
#else
    EXPECT_EQ(condition_evaluations, 1);
#endif
}

#ifndef NDEBUG
TEST(ExceptionTest, AssertionAbortsAndPrintsStacktrace)
{
    expect_assertion_aborts_and_prints_stacktrace(&trigger_assertion, "false", "trigger_assertion");
}
#endif

TEST(ExceptionTest, AlwaysAssertionAbortsAndPrintsStacktrace)
{
    expect_assertion_aborts_and_prints_stacktrace(&trigger_always_assertion, "false",
                                                  "trigger_always_assertion");
}

} // namespace
