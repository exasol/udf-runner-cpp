#include "../common/protocol_test_utils.hpp"
#include <exasol/udf/v2/arrow_bridge/record_batch_access.hpp>
#include <exasol/udf/v2/arrow_bridge/record_batch_wrapper.hpp>
#include <exasol/udf/v2/assert.hpp>
#include <exasol/udf/v2/internal/call_message_builder_impl.hpp>
#include <exasol/udf/v2/internal/call_message_view_impl.hpp>
#include <exasol/udf/v2/internal/data_schema_view_impl.hpp>
#include <exasol/udf/v2/internal/record_batch_view_impl.hpp>

#include "../../internal/assert_test_support.hpp"

#include <gtest/gtest.h>

#include <arrow/api.h>
#include <arrow/c/bridge.h>

#include <exception>
#include <memory>
#include <type_traits>
#include <utility>

namespace exasol::udf::v2::internal
{

namespace
{

    struct AssertionTerminatorSignal final : std::exception
    {
    };

} // namespace

using interface::ArrowSchemaPtr;

static_assert(std::is_abstract_v<interface::CallMessageView>);
static_assert(std::is_abstract_v<interface::OpenCallView>);
static_assert(std::is_abstract_v<interface::PayloadsView>);
static_assert(std::is_abstract_v<interface::PayloadView>);
static_assert(std::is_abstract_v<interface::PayloadValueView>);
static_assert(std::is_abstract_v<interface::ResetView>);
static_assert(std::is_abstract_v<interface::ErrorView>);

TEST(CallMessageViewTest, FrameWithoutOptionalFieldsStillHasStreamId)
{
    CallMessageViewImpl view(test::make_empty_decoded_frame(7));
    EXPECT_EQ(view.stream_id(), 7);
    EXPECT_FALSE(view.open_call());
    EXPECT_FALSE(view.payloads());
    EXPECT_FALSE(view.data_schema());
    EXPECT_FALSE(view.reset());
    EXPECT_FALSE(view.record_batch());
    EXPECT_FALSE(view.error());
    EXPECT_FALSE(view.close_call());
}

TEST(CallMessageViewTest, RejectsNullDecodedFrame)
{
    EXPECT_DEATH(
        {
            const CallMessageViewImpl view(nullptr);
            static_cast<void>(view);
        },
        "");
}

TEST(CallMessageViewTest, ReportsNullDecodedFrameBeforeTerminating)
{
    exasol::udf::v2::detail::ScopedAssertionFailureTerminator terminator{
        [] { throw AssertionTerminatorSignal{}; }};
    EXPECT_THROW((CallMessageViewImpl(nullptr)), AssertionTerminatorSignal);
}

// ArrowArrayWrapper transfers ownership from the C struct through its
// rvalue-reference constructor. NOLINTBEGIN(performance-move-const-arg)
TEST(CallMessageViewTest, ImportsAndBuildsOutgoingArrowDataThroughInterface)
{
    arrow::Int64Builder id_builder;
    ASSERT_TRUE(id_builder.Append(7).ok());
    ASSERT_TRUE(id_builder.Append(11).ok());
    std::shared_ptr<arrow::Array> ids;
    ASSERT_TRUE(id_builder.Finish(&ids).ok());
    const auto schema = arrow::schema({arrow::field("id", arrow::int64())});
    const auto source = arrow::RecordBatch::Make(schema, 2, {ids});

    ArrowSchemaPtr received_schema{new ArrowSchema{}};
    ArrowArray received_array{};
    ASSERT_TRUE(arrow::ExportRecordBatch(*source, &received_array, received_schema.get()).ok());
    DataSchemaViewImpl schema_view(std::move(received_schema), false, false);
    RecordBatchViewImpl batch_view(interface::ArrowArrayWrapper(std::move(received_array)), true);
    auto schema_owner = std::move(schema_view).take_schema();
    auto array_owner  = std::move(batch_view).take_array();
    ASSERT_NE(schema_owner, nullptr);
    auto imported_schema = arrow::ImportSchema(schema_owner.get());
    ASSERT_TRUE(imported_schema.ok());
    auto imported =
        arrow_bridge::import_record_batch(std::move(array_owner), imported_schema.ValueOrDie());
    ASSERT_TRUE(imported.ok());
    ASSERT_EQ(arrow_bridge::RecordBatchAccess::record_batch(imported.ValueOrDie()).num_rows(), 2);
    const auto imported_ids = std::static_pointer_cast<arrow::Int64Array>(
        arrow_bridge::RecordBatchAccess::record_batch(imported.ValueOrDie()).column(0));
    EXPECT_EQ(imported_ids->Value(0), 7);
    EXPECT_EQ(imported_ids->Value(1), 11);

    ArrowSchemaPtr sent_schema{new ArrowSchema{}};
    ASSERT_TRUE(arrow::ExportSchema(*imported_schema.ValueOrDie(), sent_schema.get()).ok());
    auto sent_array = arrow_bridge::export_record_batch(std::move(imported.ValueOrDie()));
    ASSERT_TRUE(sent_array.ok());
    auto outgoing = std::make_unique<CallMessageBuilderImpl>(2);
    outgoing->data_schema(std::move(sent_schema), false, false)
        .record_batch(std::move(sent_array.ValueOrDie()), true);

    const auto& outgoing_message = outgoing->message();
    ASSERT_TRUE(outgoing_message.data_schema().has_value());
    ASSERT_TRUE(outgoing_message.record_batch().has_value());
    EXPECT_EQ(outgoing_message.stream_id(), 2);
    ASSERT_NE(outgoing_message.data_schema()->schema().get(), nullptr);
    EXPECT_NE(outgoing_message.data_schema()->schema().get()->release, nullptr);
    EXPECT_TRUE(outgoing_message.record_batch()->is_end_of_group());
}
// NOLINTEND(performance-move-const-arg)

} // namespace exasol::udf::v2::internal
