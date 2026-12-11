#include <exasol/udf/v2/internal/record_batch_view_impl.hpp>

#include <gtest/gtest.h>

#include "../common/arrow_test_utils.hpp"

#include <utility>

namespace exasol::udf::v2::internal
{

// ArrowArrayWrapper transfers ownership from the C struct through its rvalue-reference constructor.
// NOLINTBEGIN(performance-move-const-arg)
TEST(RecordBatchViewTest, TransfersArrayAndReleasesItOnce)
{
    int releases = 0;
    ArrowArray array{};
    array.private_data = &releases;
    array.release      = test::count_array_release;
    {
        RecordBatchViewImpl view(interface::ArrowArrayWrapper(std::move(array)), true);
        EXPECT_TRUE(view.is_end_of_group());
        auto transferred = std::move(view).take_array();
        EXPECT_EQ(releases, 0);
    }
    EXPECT_EQ(releases, 1);
}
// NOLINTEND(performance-move-const-arg)

TEST(RecordBatchViewTest, SupportsEmptyOwner)
{
    RecordBatchViewImpl view(interface::ArrowArrayWrapper{}, false);
    EXPECT_FALSE(view.is_end_of_group());
    auto owner = std::move(view).take_array();
}

} // namespace exasol::udf::v2::internal
