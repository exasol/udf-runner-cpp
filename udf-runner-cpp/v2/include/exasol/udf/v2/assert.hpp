#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>

#include <exasol/udf/v2/exception.hpp>

namespace exasol::udf::v2::detail
{

[[nodiscard]] std::string format_stacktrace_entry(const std::size_t frame_number,
                                                  const std::string_view description,
                                                  const std::string_view source_file,
                                                  const std::uint_least32_t source_line);

[[nodiscard]] std::string format_assertion_failure(const Exception& error);

using AssertionTerminator = std::function<void()>;

// Keep production termination injectable so tests can replace abort with a throwing callback.
[[noreturn]] void assertion_failure(
    const char* expression,
    std::source_location location,
    const AssertionTerminator& terminator = [] { std::abort(); });

// Temporarily overrides assertion termination on the current thread so tests can observe
// assertion failures without aborting the process.
class ScopedAssertionFailureTerminator
{
public:
    explicit ScopedAssertionFailureTerminator(AssertionTerminator terminator);
    ~ScopedAssertionFailureTerminator();
    ScopedAssertionFailureTerminator(const ScopedAssertionFailureTerminator&)            = delete;
    ScopedAssertionFailureTerminator& operator=(const ScopedAssertionFailureTerminator&) = delete;
    ScopedAssertionFailureTerminator(ScopedAssertionFailureTerminator&&)                 = delete;
    ScopedAssertionFailureTerminator& operator=(ScopedAssertionFailureTerminator&&)      = delete;

private:
    const AssertionTerminator* previous_;
    AssertionTerminator terminator_;
};

[[noreturn]] void assertion_failure_with_abort(const char* expression,
                                               std::source_location location);

template <typename FailureHandler>
inline void assertion_check(const bool condition,
                            const char* expression,
                            const std::source_location location,
                            FailureHandler&& failure_handler)
{
    if (!condition)
    {
        std::forward<FailureHandler>(failure_handler)(expression, location);
    }
}

struct AssertionAbortHandler
{
    [[noreturn]] void operator()(const char* expression, const std::source_location location) const
    {
        assertion_failure_with_abort(expression, location);
    }
};

inline void assertion_check(const bool condition,
                            const char* expression,
                            const std::source_location location)
{
    assertion_check(condition, expression, location, AssertionAbortHandler{});
}

} // namespace exasol::udf::v2::detail

// Wrap the macro in one statement so it is safe to use in if/else control flow.
#define EXASOL_UDF_ASSERT_ALWAYS(condition)                                                  \
    do                                                                                       \
    {                                                                                        \
        ::exasol::udf::v2::detail::assertion_check(static_cast<bool>(condition), #condition, \
                                                   std::source_location::current());         \
    } while (false)

#ifndef NDEBUG
#define EXASOL_UDF_ASSERT(condition)                                                         \
    do                                                                                       \
    {                                                                                        \
        ::exasol::udf::v2::detail::assertion_check(static_cast<bool>(condition), #condition, \
                                                   std::source_location::current());         \
    } while (false)
#else
// Keep the argument out of the expansion so it is not evaluated in release builds.
#define EXASOL_UDF_ASSERT(condition) \
    do                               \
    {                                \
    } while (false)
#endif
