#include "assert_test_support.hpp"

#include <utility>

namespace exasol::udf::v2::detail
{

ScopedAssertionFailureTerminator::ScopedAssertionFailureTerminator(AssertionTerminator terminator)
    : previous_(active_assertion_terminator()), terminator_(std::move(terminator))
{
    active_assertion_terminator() = &terminator_;
}

ScopedAssertionFailureTerminator::~ScopedAssertionFailureTerminator()
{
    active_assertion_terminator() = previous_;
}

} // namespace exasol::udf::v2::detail
