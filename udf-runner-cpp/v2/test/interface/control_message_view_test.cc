#include "../common/protocol_test_utils.hpp"
#include <exasol/udf/v2/assert.hpp>
#include <exasol/udf/v2/internal/control_message_view_impl.hpp>

#include "../../internal/assert_test_support.hpp"

#include <gtest/gtest.h>

#include <exception>
#include <type_traits>

namespace exasol::udf::v2::internal
{

namespace
{

    struct AssertionTerminatorSignal final : std::exception
    {
    };

} // namespace

static_assert(std::is_abstract_v<interface::ControlMessageView>);
static_assert(std::is_abstract_v<interface::ServerCapabilitiesView>);
static_assert(std::is_abstract_v<interface::VersionView>);

TEST(ControlMessageViewTest, FrameWithoutOptionalFieldsStillHasStreamId)
{
    const ControlMessageViewImpl view(test::make_empty_decoded_frame(0));
    EXPECT_EQ(view.stream_id(), 0);
    EXPECT_FALSE(view.server_capabilities());
    EXPECT_FALSE(view.payloads());
    EXPECT_FALSE(view.error());
    EXPECT_FALSE(view.keep_alive());
    EXPECT_FALSE(view.close_connection());
}

TEST(ControlMessageViewTest, RejectsNullDecodedFrame)
{
    EXPECT_DEATH(
        {
            const ControlMessageViewImpl view(nullptr);
            static_cast<void>(view);
        },
        "");
}

TEST(ControlMessageViewTest, ReportsNullDecodedFrameBeforeTerminating)
{
    exasol::udf::v2::detail::ScopedAssertionFailureTerminator terminator{
        [] { throw AssertionTerminatorSignal{}; }};
    EXPECT_THROW((ControlMessageViewImpl(nullptr)), AssertionTerminatorSignal);
}

} // namespace exasol::udf::v2::internal
