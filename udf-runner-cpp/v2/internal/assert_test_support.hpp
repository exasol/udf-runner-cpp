#pragma once

#include <exasol/udf/v2/assert.hpp>

namespace exasol::udf::v2::detail
{

const AssertionTerminator*& active_assertion_terminator();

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
    const AssertionTerminator* previous_ = active_assertion_terminator();
    AssertionTerminator terminator_;
};

} // namespace exasol::udf::v2::detail
