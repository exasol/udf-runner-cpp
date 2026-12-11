#pragma once

#include <cstdlib>
#include <functional>
#include <source_location>

namespace exasol::udf::v2::detail
{

using AssertionTerminator = std::function<void()>;

// Test support for observing assertion failures without aborting the process.
[[noreturn]] void assertion_failure(
    const char* expression,
    std::source_location location,
    const AssertionTerminator& terminator = [] { std::abort(); });

// Temporarily overrides assertion termination on the current thread for tests.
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

} // namespace exasol::udf::v2::detail
