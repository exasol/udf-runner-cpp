#include <exasol/udf/v2/interface/message_view/call_message_view.hpp>
#include <exasol/udf/v2/interface/message_view/control_message_view.hpp>
#include <exasol/udf/v2/internal/call_message_view_impl.hpp>
#include <exasol/udf/v2/internal/control_message_view_impl.hpp>
#include <exasol/udf/v2/udf_protocol.hpp>

#include <cassert>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace
{

bool verify_frame(const exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder& builder)
{
    exasol::udf::v2::third_party::flatbuffers::Verifier verifier(builder.GetBufferPointer(),
                                                                 builder.GetSize());
    return exasol::udf::protocol::VerifyFrameBuffer(verifier);
}

template <typename... FrameFields>
auto create_frame(exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder& builder,
                  const std::uint64_t stream_id,
                  FrameFields&&... fields)
{
    return exasol::udf::protocol::CreateFrame(builder, stream_id,
                                              std::forward<FrameFields>(fields)...);
}

} // namespace

TEST(UdfProtocolTest, EncodesProtocolFrames)
{
    {
        exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
        const auto version      = exasol::udf::protocol::CreateVersion(builder, 2, 0);
        const auto capabilities = exasol::udf::protocol::CreateServerCapabilities(
            builder, version, exasol::udf::protocol::Endianness_Little, 4);
        const auto high_level_name = builder.CreateString("exasol.udf");
        const auto high_level_name_value =
            exasol::udf::protocol::CreateStringPayload(builder, high_level_name);
        const auto high_level_name_payload = exasol::udf::protocol::CreatePayload(
            builder, builder.CreateString("high_level_name"),
            exasol::udf::protocol::PayloadValue_StringPayload, high_level_name_value.Union());
        const auto high_level_version = builder.CreateString("2.0-dev");
        const auto high_level_version_value =
            exasol::udf::protocol::CreateStringPayload(builder, high_level_version);
        const auto high_level_version_payload = exasol::udf::protocol::CreatePayload(
            builder, builder.CreateString("high_level_version"),
            exasol::udf::protocol::PayloadValue_StringPayload, high_level_version_value.Union());
        const auto capability_payloads = builder.CreateVector(
            std::vector<
                exasol::udf::v2::third_party::flatbuffers::Offset<exasol::udf::protocol::Payload>>{
                high_level_name_payload, high_level_version_payload});
        const auto payloads = exasol::udf::protocol::CreatePayloads(builder, capability_payloads);
        const auto control_message = exasol::udf::protocol::CreateControlMessage(
            builder, payloads, 0, 0, 0, 0,
            exasol::udf::protocol::ControlMessageValue_ServerCapabilities, capabilities.Union());
        const auto frame = create_frame(builder, 0, control_message);
        builder.Finish(frame);

        assert(verify_frame(builder));
        const auto* decoded = exasol::udf::protocol::GetFrame(builder.GetBufferPointer());
        const auto* decoded_capabilities =
            decoded->control_message()->value_as_ServerCapabilities();
        assert(decoded->stream_id() == 0);
        assert(decoded_capabilities->supported_version()->major() == 2);
        assert(decoded_capabilities->supported_version()->minor() == 0);
        assert(decoded_capabilities->endianness() == exasol::udf::protocol::Endianness_Little);
        assert(decoded_capabilities->number_of_supported_workers() == 4);
        assert(decoded_capabilities->number_of_supported_workers() > 0);
        assert(decoded->control_message()->payloads()->payloads()->size() == 2);
        assert(decoded->control_message()->payloads()->payloads()->Get(0)->name()->str() ==
               "high_level_name");
        assert(decoded->control_message()
                   ->payloads()
                   ->payloads()
                   ->Get(0)
                   ->payload_as_StringPayload()
                   ->value()
                   ->str() == "exasol.udf");
        assert(decoded->control_message()->payloads()->payloads()->Get(1)->name()->str() ==
               "high_level_version");
        assert(decoded->control_message()
                   ->payloads()
                   ->payloads()
                   ->Get(1)
                   ->payload_as_StringPayload()
                   ->value()
                   ->str() == "2.0-dev");
    }

    {
        exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
        const auto call_name       = builder.CreateString("example");
        const auto open_call       = exasol::udf::protocol::CreateOpenCall(builder, call_name);
        const auto control_message = exasol::udf::protocol::CreateControlMessage(
            builder, 0, 0, 1024, 0, 0, exasol::udf::protocol::ControlMessageValue_OpenCall,
            open_call.Union());
        const auto frame = create_frame(builder, 7, control_message);
        builder.Finish(frame);

        assert(verify_frame(builder));
        const auto* decoded = exasol::udf::protocol::GetFrame(builder.GetBufferPointer());
        assert(decoded->stream_id() == 7);
        assert(decoded->data_record_batch_metadata() == nullptr);
        assert(decoded->control_message()->value_type() ==
               exasol::udf::protocol::ControlMessageValue_OpenCall);
        assert(decoded->control_message()->value_as_OpenCall()->call_name()->str() == "example");
        assert(decoded->control_message()->reset() == nullptr);
        assert(decoded->control_message()->next_send_budget_in_bytes() == 1024);
    }

    {
        exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
        const auto reset           = exasol::udf::protocol::CreateReset(builder, 73);
        const auto control_message = exasol::udf::protocol::CreateControlMessage(
            builder, 0, reset, 0, 0, 0, exasol::udf::protocol::ControlMessageValue_NONE, 0);
        const auto frame = create_frame(builder, 7, control_message);
        builder.Finish(frame);

        assert(verify_frame(builder));
        const auto* decoded = exasol::udf::protocol::GetFrame(builder.GetBufferPointer());
        assert(decoded->control_message()->reset()->row_id() == 73);
        assert(decoded->control_message()->next_send_budget_in_bytes() == 0);
    }

    {
        exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
        const std::vector<exasol::udf::protocol::FieldNode> nodes_data{{3, 1}};
        const std::vector<exasol::udf::protocol::Buffer> buffers_data{{8, 16}};
        const auto nodes                  = builder.CreateVectorOfStructs(nodes_data);
        const auto buffers                = builder.CreateVectorOfStructs(buffers_data);
        const auto variadic_buffer_counts = builder.CreateVector<int64_t>({2});
        const auto batch                  = exasol::udf::protocol::CreateDataRecordBatchMetadata(
            builder, exasol::udf::protocol::BufferTransport_Inline, true, 3, nodes, buffers,
            variadic_buffer_counts);
        const auto frame = create_frame(builder, 7, 0, batch);
        builder.Finish(frame);

        assert(verify_frame(builder));
        const auto* decoded = exasol::udf::protocol::GetFrame(builder.GetBufferPointer());
        assert(decoded->control_message() == nullptr);
        assert(decoded->data_record_batch_metadata()->length() == 3);
        assert(decoded->data_record_batch_metadata()->nodes()->Get(0)->length() == 3);
        assert(decoded->data_record_batch_metadata()->nodes()->Get(0)->null_count() == 1);
        assert(decoded->data_record_batch_metadata()->buffers()->Get(0)->offset() == 8);
        assert(decoded->data_record_batch_metadata()->buffers()->Get(0)->length() == 16);
        assert(decoded->data_record_batch_metadata()->variadic_buffer_counts()->Get(0) == 2);
    }

    {
        exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
        const auto call_name       = builder.CreateString("first_batch");
        const auto open_call       = exasol::udf::protocol::CreateOpenCall(builder, call_name);
        const auto control_message = exasol::udf::protocol::CreateControlMessage(
            builder, 0, 0, 1024, 0, 0, exasol::udf::protocol::ControlMessageValue_OpenCall,
            open_call.Union());
        const auto batch = exasol::udf::protocol::CreateDataRecordBatchMetadata(builder);
        const auto frame = create_frame(builder, 7, control_message, batch);
        builder.Finish(frame);

        assert(verify_frame(builder));
        const auto* decoded = exasol::udf::protocol::GetFrame(builder.GetBufferPointer());
        assert(decoded->control_message()->value_as_OpenCall()->call_name()->str() ==
               "first_batch");
        assert(decoded->data_record_batch_metadata() != nullptr);
    }

    {
        exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
        const auto close_call       = exasol::udf::protocol::CreateCloseCall(builder);
        const auto close_connection = exasol::udf::protocol::CreateCloseConnection(builder);
        const auto close_control =
            exasol::udf::protocol::CreateCloseControlMessage(builder, close_call, close_connection);
        const auto error_code    = builder.CreateString("example_error");
        const auto error_message = builder.CreateString("example failure");
        const auto error = exasol::udf::protocol::CreateError(builder, error_code, error_message);
        const auto control_message = exasol::udf::protocol::CreateControlMessage(
            builder, 0, 0, 0, 0, error,
            exasol::udf::protocol::ControlMessageValue_CloseControlMessage, close_control.Union());
        const auto frame = create_frame(builder, 7, control_message);
        builder.Finish(frame);

        assert(verify_frame(builder));
        const auto* decoded       = exasol::udf::protocol::GetFrame(builder.GetBufferPointer());
        const auto* decoded_close = decoded->control_message()->value_as_CloseControlMessage();
        assert(decoded_close->close_call() != nullptr);
        assert(decoded_close->close_connection() != nullptr);
        assert(decoded->control_message()->error()->message()->str() == "example failure");
    }
}

TEST(UdfProtocolTest, DataSchemaRoundTripsAsStandaloneFlatbufferRoot)
{
    using exasol::udf::protocol::CreateDataSchema;
    using exasol::udf::protocol::CreateField;
    using exasol::udf::protocol::CreateInt;
    using exasol::udf::protocol::CreateKeyValue;
    using exasol::udf::protocol::CreateSchema;
    using exasol::udf::protocol::CreateUtf8;
    using exasol::udf::protocol::Type_Int;
    using exasol::udf::protocol::Type_Utf8;
    using exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder;
    using exasol::udf::v2::third_party::flatbuffers::Verifier;

    FlatBufferBuilder builder;
    const auto group_id_type  = CreateInt(builder, 64, true);
    const auto group_id_field = CreateField(builder, builder.CreateString("__group_id"), false,
                                            Type_Int, group_id_type.Union());

    const auto value_type      = CreateUtf8(builder);
    const auto metadata        = CreateKeyValue(builder, builder.CreateString("exasol:type_name"),
                                                builder.CreateString("VARCHAR(100)"));
    const auto metadata_vector = builder.CreateVector(
        std::vector<
            exasol::udf::v2::third_party::flatbuffers::Offset<exasol::udf::protocol::KeyValue>>{
            metadata});
    const auto value_field = CreateField(builder, builder.CreateString("value"), true, Type_Utf8,
                                         value_type.Union(), 0, metadata_vector);
    const auto fields      = builder.CreateVector(
        std::vector<
            exasol::udf::v2::third_party::flatbuffers::Offset<exasol::udf::protocol::Field>>{
            group_id_field, value_field});
    const auto schema      = CreateSchema(builder, fields);
    const auto data_schema = CreateDataSchema(builder, schema, true, false);

    // DataSchema has no generated root convenience functions because Frame is
    // the protocol's declared root type. Finish the table directly to encode a
    // standalone DataSchema buffer for a high-level BinaryPayload.
    builder.Finish(data_schema);
    const std::vector<std::uint8_t> encoded(builder.GetBufferPointer(),
                                            builder.GetBufferPointer() + builder.GetSize());

    Verifier verifier(encoded.data(), encoded.size());
    ASSERT_TRUE(verifier.VerifyBuffer<exasol::udf::protocol::DataSchema>());

    const auto* decoded =
        exasol::udf::v2::third_party::flatbuffers::GetRoot<exasol::udf::protocol::DataSchema>(
            encoded.data());
    ASSERT_NE(decoded, nullptr);
    ASSERT_NE(decoded->schema(), nullptr);
    ASSERT_NE(decoded->schema()->fields(), nullptr);
    ASSERT_EQ(decoded->schema()->fields()->size(), 2);
    EXPECT_TRUE(decoded->has_group_id());
    EXPECT_FALSE(decoded->has_row_id());

    const auto* decoded_group_id = decoded->schema()->fields()->Get(0);
    EXPECT_EQ(decoded_group_id->name()->str(), "__group_id");
    EXPECT_EQ(decoded_group_id->type_type(), Type_Int);
    ASSERT_NE(decoded_group_id->type_as_Int(), nullptr);
    EXPECT_EQ(decoded_group_id->type_as_Int()->bit_width(), 64);
    EXPECT_TRUE(decoded_group_id->type_as_Int()->is_signed());

    const auto* decoded_value = decoded->schema()->fields()->Get(1);
    EXPECT_EQ(decoded_value->name()->str(), "value");
    EXPECT_TRUE(decoded_value->nullable());
    EXPECT_EQ(decoded_value->type_type(), Type_Utf8);
    ASSERT_NE(decoded_value->type_as_Utf8(), nullptr);
    ASSERT_NE(decoded_value->custom_metadata(), nullptr);
    ASSERT_EQ(decoded_value->custom_metadata()->size(), 1);
    EXPECT_EQ(decoded_value->custom_metadata()->Get(0)->key()->str(), "exasol:type_name");
    EXPECT_EQ(decoded_value->custom_metadata()->Get(0)->value()->str(), "VARCHAR(100)");
}

TEST(UdfProtocolTest, DecodedFrameOwnsBufferForGeneratedViews)
{
    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
    const auto version      = exasol::udf::protocol::CreateVersion(builder, 2, 0);
    const auto capabilities = exasol::udf::protocol::CreateServerCapabilities(
        builder, version, exasol::udf::protocol::Endianness_Little, 4);
    const auto error_code    = builder.CreateString("example_error");
    const auto error_message = builder.CreateString("example failure");
    const auto error = exasol::udf::protocol::CreateError(builder, error_code, error_message);
    const auto payload_name  = builder.CreateString("name");
    const auto payload_value = builder.CreateString("value");
    const auto payload_data  = exasol::udf::protocol::CreateStringPayload(builder, payload_value);
    const auto payload       = exasol::udf::protocol::CreatePayload(
        builder, payload_name, exasol::udf::protocol::PayloadValue_StringPayload,
        payload_data.Union());
    const auto payloads = exasol::udf::protocol::CreatePayloads(
        builder, builder.CreateVector(std::vector<exasol::udf::v2::third_party::flatbuffers::Offset<
                                          exasol::udf::protocol::Payload>>{payload}));
    const auto control_message = exasol::udf::protocol::CreateControlMessage(
        builder, payloads, 0, 0, 0, error,
        exasol::udf::protocol::ControlMessageValue_ServerCapabilities, capabilities.Union());
    const auto frame = create_frame(builder, 0, control_message);
    builder.Finish(frame);

    const std::vector<std::uint8_t> encoded(builder.GetBufferPointer(),
                                            builder.GetBufferPointer() + builder.GetSize());
    auto decoded = exasol::udf::protocol::DecodedFrame::decode(encoded);
    ASSERT_TRUE(decoded.has_value());

    const auto* control = decoded->frame().control_message();
    ASSERT_NE(control, nullptr);
    ASSERT_NE(control->value_as_ServerCapabilities(), nullptr);
    EXPECT_EQ(control->value_as_ServerCapabilities()->supported_version()->major(), 2);
    ASSERT_NE(control->payloads(), nullptr);
    EXPECT_EQ(control->payloads()->payloads()->Get(0)->name()->str(), "name");
    ASSERT_NE(control->error(), nullptr);
    EXPECT_EQ(control->error()->message()->str(), "example failure");

    const auto decoded_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded.value()));
    const exasol::udf::v2::internal::ControlMessageViewImpl control_view(decoded_frame);
    EXPECT_TRUE(control_view.server_capabilities());
    EXPECT_EQ(control_view.server_capabilities()->supported_version()->major(), 2);
    const auto payload_views = control_view.payloads();
    ASSERT_TRUE(payload_views);
    const auto payload_view = payload_views->at(0);
    ASSERT_TRUE(payload_view);
    ASSERT_TRUE(payload_view->name());
    EXPECT_EQ(*payload_view->name(), "name");
    const auto payload_value_view = payload_view->value();
    ASSERT_TRUE(payload_value_view);
    EXPECT_EQ(payload_value_view->type(), exasol::udf::v2::interface::PayloadType::String);
    ASSERT_TRUE(payload_value_view->string_value());
    EXPECT_EQ(*payload_value_view->string_value(), "value");
    const auto error_view = control_view.error();
    EXPECT_TRUE(error_view);
    ASSERT_TRUE(error_view->message());
    EXPECT_EQ(*error_view->message(), "example failure");
}

TEST(UdfProtocolTest, ControlViewHandlesMissingErrorStrings)
{
    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder missing_error_fields_builder;
    const auto missing_error_fields =
        exasol::udf::protocol::CreateError(missing_error_fields_builder);
    const auto keep_alive = exasol::udf::protocol::CreateKeepAlive(missing_error_fields_builder);
    const auto control_with_missing_error_fields = exasol::udf::protocol::CreateControlMessage(
        missing_error_fields_builder, 0, 0, 0, 0, missing_error_fields,
        exasol::udf::protocol::ControlMessageValue_KeepAlive, keep_alive.Union());
    const auto frame_with_missing_error_fields =
        create_frame(missing_error_fields_builder, 0, control_with_missing_error_fields);
    missing_error_fields_builder.Finish(frame_with_missing_error_fields);
    const std::vector<std::uint8_t> encoded_missing_error_fields(
        missing_error_fields_builder.GetBufferPointer(),
        missing_error_fields_builder.GetBufferPointer() + missing_error_fields_builder.GetSize());
    auto decoded_missing_error_fields =
        exasol::udf::protocol::DecodedFrame::decode(encoded_missing_error_fields);
    ASSERT_TRUE(decoded_missing_error_fields.has_value());
    const auto frame_with_missing_error_fields_owner =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(
            std::move(decoded_missing_error_fields.value()));
    const exasol::udf::v2::internal::ControlMessageViewImpl view_with_missing_error_fields(
        frame_with_missing_error_fields_owner);
    ASSERT_TRUE(view_with_missing_error_fields.error());
    EXPECT_FALSE(view_with_missing_error_fields.error()->code());
    EXPECT_FALSE(view_with_missing_error_fields.error()->message());
}

TEST(UdfProtocolTest, FrameBackedCallViewPopulatesHighLevelFields)
{
    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
    const auto call_name     = builder.CreateString("example");
    const auto open_call     = exasol::udf::protocol::CreateOpenCall(builder, call_name);
    const auto error_code    = builder.CreateString("example_error");
    const auto error_message = builder.CreateString("example failure");
    const auto error = exasol::udf::protocol::CreateError(builder, error_code, error_message);
    const auto control_message = exasol::udf::protocol::CreateControlMessage(
        builder, 0, 0, 0, 0, error, exasol::udf::protocol::ControlMessageValue_OpenCall,
        open_call.Union());
    const auto frame = create_frame(builder, 7, control_message);
    builder.Finish(frame);

    const std::vector<std::uint8_t> encoded(builder.GetBufferPointer(),
                                            builder.GetBufferPointer() + builder.GetSize());
    auto decoded = exasol::udf::protocol::DecodedFrame::decode(encoded);
    ASSERT_TRUE(decoded.has_value());

    const auto decoded_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded.value()));
    const exasol::udf::v2::internal::CallMessageViewImpl call_view(decoded_frame);
    EXPECT_EQ(call_view.stream_id(), 7);
    EXPECT_TRUE(call_view.open_call());
    ASSERT_TRUE(call_view.open_call()->call_name());
    EXPECT_EQ(*call_view.open_call()->call_name(), "example");
    EXPECT_TRUE(call_view.error());
    ASSERT_TRUE(call_view.error()->code());
    EXPECT_EQ(*call_view.error()->code(), "example_error");

    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder batch_builder;
    const auto batch       = exasol::udf::protocol::CreateDataRecordBatchMetadata(batch_builder);
    const auto batch_frame = create_frame(batch_builder, 7, 0, batch);
    batch_builder.Finish(batch_frame);
    const std::vector<std::uint8_t> encoded_batch(
        batch_builder.GetBufferPointer(),
        batch_builder.GetBufferPointer() + batch_builder.GetSize());
    auto decoded_batch = exasol::udf::protocol::DecodedFrame::decode(encoded_batch);
    ASSERT_TRUE(decoded_batch.has_value());
    const auto decoded_batch_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded_batch.value()));
    exasol::udf::v2::internal::CallMessageViewImpl batch_view(decoded_batch_frame);
    EXPECT_FALSE(batch_view.record_batch());

    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder close_builder;
    const auto close_call       = exasol::udf::protocol::CreateCloseCall(close_builder);
    const auto close_connection = exasol::udf::protocol::CreateCloseConnection(close_builder);
    const auto close_control    = exasol::udf::protocol::CreateCloseControlMessage(
        close_builder, close_call, close_connection);
    const auto close_message = exasol::udf::protocol::CreateControlMessage(
        close_builder, 0, 0, 0, 0, 0,
        exasol::udf::protocol::ControlMessageValue_CloseControlMessage, close_control.Union());
    const auto close_frame = create_frame(close_builder, 7, close_message);
    close_builder.Finish(close_frame);
    const std::vector<std::uint8_t> encoded_close(
        close_builder.GetBufferPointer(),
        close_builder.GetBufferPointer() + close_builder.GetSize());
    auto decoded_close = exasol::udf::protocol::DecodedFrame::decode(encoded_close);
    ASSERT_TRUE(decoded_close.has_value());
    const auto decoded_close_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded_close.value()));
    EXPECT_TRUE(exasol::udf::v2::internal::CallMessageViewImpl(decoded_close_frame).close_call());
    EXPECT_TRUE(
        exasol::udf::v2::internal::ControlMessageViewImpl(decoded_close_frame).close_connection());
}

TEST(UdfProtocolTest, FrameBackedViewsExposeFlatbufferFields)
{
    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
    const auto call_name     = builder.CreateString("example");
    const auto open_call     = exasol::udf::protocol::CreateOpenCall(builder, call_name);
    const auto reset         = exasol::udf::protocol::CreateReset(builder, 42);
    const auto error_code    = builder.CreateString("example_error");
    const auto error_message = builder.CreateString("example failure");
    const auto error = exasol::udf::protocol::CreateError(builder, error_code, error_message);
    const auto payload_name  = builder.CreateString("name");
    const auto payload_value = builder.CreateString("value");
    const auto payload_data  = exasol::udf::protocol::CreateStringPayload(builder, payload_value);
    const auto payload       = exasol::udf::protocol::CreatePayload(
        builder, payload_name, exasol::udf::protocol::PayloadValue_StringPayload,
        payload_data.Union());
    const auto payloads = exasol::udf::protocol::CreatePayloads(
        builder, builder.CreateVector(std::vector<exasol::udf::v2::third_party::flatbuffers::Offset<
                                          exasol::udf::protocol::Payload>>{payload}));
    const auto control_message = exasol::udf::protocol::CreateControlMessage(
        builder, payloads, reset, 2048, 0, error,
        exasol::udf::protocol::ControlMessageValue_OpenCall, open_call.Union());
    const auto frame = create_frame(builder, 7, control_message);
    builder.Finish(frame);

    const std::vector<std::uint8_t> encoded(builder.GetBufferPointer(),
                                            builder.GetBufferPointer() + builder.GetSize());
    auto decoded = exasol::udf::protocol::DecodedFrame::decode(encoded);
    ASSERT_TRUE(decoded.has_value());
    const auto decoded_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded.value()));

    const exasol::udf::v2::internal::CallMessageViewImpl call_view(decoded_frame);
    const auto call_payloads = call_view.payloads();
    ASSERT_TRUE(call_payloads);
    ASSERT_TRUE(call_payloads->at(0));
    ASSERT_TRUE(call_payloads->at(0)->name());
    EXPECT_EQ(*call_payloads->at(0)->name(), "name");
    EXPECT_TRUE(call_view.reset());
    EXPECT_EQ(call_view.reset()->row_id(), 42);
    EXPECT_EQ(decoded_frame->frame().control_message()->next_send_budget_in_bytes(), 2048);
    const exasol::udf::v2::internal::ControlMessageViewImpl control_view(decoded_frame);
    EXPECT_EQ(control_view.stream_id(), 7);
    const auto control_payloads = control_view.payloads();
    ASSERT_TRUE(control_payloads);
    ASSERT_TRUE(control_payloads->at(0));
    ASSERT_TRUE(control_payloads->at(0)->name());
    EXPECT_EQ(*control_payloads->at(0)->name(), "name");
    EXPECT_FALSE(control_view.keep_alive());
    EXPECT_FALSE(control_view.server_capabilities());
}

TEST(UdfProtocolTest, DataOnlyFrameProducesEmptyProtocolViews)
{
    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
    const auto batch = exasol::udf::protocol::CreateDataRecordBatchMetadata(builder);
    const auto frame = create_frame(builder, 1, 0, batch);
    builder.Finish(frame);
    const std::vector<std::uint8_t> encoded(builder.GetBufferPointer(),
                                            builder.GetBufferPointer() + builder.GetSize());
    auto decoded = exasol::udf::protocol::DecodedFrame::decode(encoded);
    ASSERT_TRUE(decoded.has_value());
    const auto decoded_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded.value()));
    const exasol::udf::v2::internal::CallMessageViewImpl call_view(decoded_frame);
    const exasol::udf::v2::internal::ControlMessageViewImpl control_view(decoded_frame);
    EXPECT_EQ(call_view.stream_id(), 1);
    EXPECT_EQ(control_view.stream_id(), 1);
    EXPECT_FALSE(call_view.open_call());
    EXPECT_FALSE(control_view.server_capabilities());
    EXPECT_FALSE(control_view.payloads());
}

TEST(UdfProtocolTest, FrameScalarStreamIdPreservesControlStreamZero)
{
    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
    const auto frame = create_frame(builder, 0, 0, 0);
    builder.Finish(frame);
    const std::span<const std::uint8_t> encoded(builder.GetBufferPointer(), builder.GetSize());
    auto decoded = exasol::udf::protocol::DecodedFrame::decode(encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->frame().stream_id(), 0);
}

TEST(UdfProtocolTest, RejectsEmptyAndInvalidFrames)
{
    EXPECT_FALSE(exasol::udf::protocol::DecodedFrame::decode({}).has_value());
    const std::vector<std::uint8_t> invalid{0, 1, 2, 3};
    EXPECT_FALSE(exasol::udf::protocol::DecodedFrame::decode(invalid).has_value());
}

TEST(UdfProtocolTest, ViewsHandleMissingOptionalFlatbufferFields)
{
    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder call_builder;
    const auto open_call       = exasol::udf::protocol::CreateOpenCall(call_builder);
    const auto error           = exasol::udf::protocol::CreateError(call_builder);
    const auto control_message = exasol::udf::protocol::CreateControlMessage(
        call_builder, 0, 0, 0, 0, error, exasol::udf::protocol::ControlMessageValue_OpenCall,
        open_call.Union());
    const auto frame = create_frame(call_builder, 0, control_message);
    call_builder.Finish(frame);
    const std::vector<std::uint8_t> encoded_call(
        call_builder.GetBufferPointer(), call_builder.GetBufferPointer() + call_builder.GetSize());
    auto decoded_call = exasol::udf::protocol::DecodedFrame::decode(encoded_call);
    ASSERT_TRUE(decoded_call.has_value());
    const auto call_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded_call.value()));
    const exasol::udf::v2::internal::CallMessageViewImpl call_view(call_frame);
    EXPECT_TRUE(call_view.open_call());
    EXPECT_FALSE(call_view.open_call()->call_name());
    ASSERT_TRUE(call_view.error());
    EXPECT_FALSE(call_view.error()->code());
    EXPECT_FALSE(call_view.error()->message());

    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder capabilities_builder;
    const auto capabilities = exasol::udf::protocol::CreateServerCapabilities(capabilities_builder);
    const auto capabilities_control = exasol::udf::protocol::CreateControlMessage(
        capabilities_builder, 0, 0, 0, 0, 0,
        exasol::udf::protocol::ControlMessageValue_ServerCapabilities, capabilities.Union());
    const auto capabilities_frame = create_frame(capabilities_builder, 0, capabilities_control);
    capabilities_builder.Finish(capabilities_frame);
    const std::vector<std::uint8_t> encoded_capabilities(
        capabilities_builder.GetBufferPointer(),
        capabilities_builder.GetBufferPointer() + capabilities_builder.GetSize());
    auto decoded_capabilities = exasol::udf::protocol::DecodedFrame::decode(encoded_capabilities);
    ASSERT_TRUE(decoded_capabilities.has_value());
    const auto capabilities_decoded_frame = std::make_shared<exasol::udf::protocol::DecodedFrame>(
        std::move(decoded_capabilities.value()));
    const exasol::udf::v2::internal::ControlMessageViewImpl capabilities_view(
        capabilities_decoded_frame);
    ASSERT_TRUE(capabilities_view.server_capabilities());
    EXPECT_FALSE(capabilities_view.server_capabilities()->supported_version());

    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder close_builder;
    const auto close_control = exasol::udf::protocol::CreateCloseControlMessage(close_builder);
    const auto close_message = exasol::udf::protocol::CreateControlMessage(
        close_builder, 0, 0, 0, 0, 0,
        exasol::udf::protocol::ControlMessageValue_CloseControlMessage, close_control.Union());
    const auto close_frame = create_frame(close_builder, 0, close_message);
    close_builder.Finish(close_frame);
    const std::vector<std::uint8_t> encoded_close(
        close_builder.GetBufferPointer(),
        close_builder.GetBufferPointer() + close_builder.GetSize());
    auto decoded_close = exasol::udf::protocol::DecodedFrame::decode(encoded_close);
    ASSERT_TRUE(decoded_close.has_value());
    const auto close_decoded_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded_close.value()));
    EXPECT_FALSE(exasol::udf::v2::internal::CallMessageViewImpl(close_decoded_frame).close_call());
    EXPECT_FALSE(
        exasol::udf::v2::internal::ControlMessageViewImpl(close_decoded_frame).close_connection());
}

TEST(UdfProtocolTest, FrameBackedControlViewDecodesCapabilitiesAndKeepAlive)
{
    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder builder;
    const auto version      = exasol::udf::protocol::CreateVersion(builder, 2, 2);
    const auto capabilities = exasol::udf::protocol::CreateServerCapabilities(
        builder, version, exasol::udf::protocol::Endianness_Big, 8);
    const auto control_message = exasol::udf::protocol::CreateControlMessage(
        builder, 0, 0, 0, 0, 0, exasol::udf::protocol::ControlMessageValue_ServerCapabilities,
        capabilities.Union());
    const auto frame = create_frame(builder, 0, control_message);
    builder.Finish(frame);

    const std::vector<std::uint8_t> encoded(builder.GetBufferPointer(),
                                            builder.GetBufferPointer() + builder.GetSize());
    auto decoded = exasol::udf::protocol::DecodedFrame::decode(encoded);
    ASSERT_TRUE(decoded.has_value());
    const auto decoded_frame =
        std::make_shared<exasol::udf::protocol::DecodedFrame>(std::move(decoded.value()));
    const exasol::udf::v2::internal::ControlMessageViewImpl view(decoded_frame);

    EXPECT_TRUE(view.server_capabilities());
    EXPECT_EQ(view.server_capabilities()->supported_version()->major(), 2);
    EXPECT_EQ(view.server_capabilities()->supported_version()->minor(), 2);
    EXPECT_EQ(view.server_capabilities()->number_of_supported_workers(), 8);
    ASSERT_TRUE(view.server_capabilities());
    EXPECT_EQ(view.server_capabilities()->endianness(),
              exasol::udf::v2::interface::Endianness::Big);

    exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder keep_alive_builder;
    const auto keep_alive         = exasol::udf::protocol::CreateKeepAlive(keep_alive_builder);
    const auto keep_alive_control = exasol::udf::protocol::CreateControlMessage(
        keep_alive_builder, 0, 0, 0, 0, 0, exasol::udf::protocol::ControlMessageValue_KeepAlive,
        keep_alive.Union());
    const auto keep_alive_frame = create_frame(keep_alive_builder, 0, keep_alive_control);
    keep_alive_builder.Finish(keep_alive_frame);
    const std::vector<std::uint8_t> keep_alive_encoded(
        keep_alive_builder.GetBufferPointer(),
        keep_alive_builder.GetBufferPointer() + keep_alive_builder.GetSize());
    auto decoded_keep_alive = exasol::udf::protocol::DecodedFrame::decode(keep_alive_encoded);
    ASSERT_TRUE(decoded_keep_alive.has_value());
    const auto keep_alive_view = std::make_shared<exasol::udf::protocol::DecodedFrame>(
        std::move(decoded_keep_alive.value()));
    const exasol::udf::v2::internal::ControlMessageViewImpl keep_alive_control_view(
        keep_alive_view);
    ASSERT_TRUE(keep_alive_control_view.keep_alive());
}

TEST(UdfProtocolTest, FrameBackedViewsHandleAbsentPayloadValuesAndNestedFields)
{
    using namespace exasol::udf;
    using exasol::udf::v2::interface::PayloadType;
    using exasol::udf::v2::internal::CallMessageViewImpl;
    using exasol::udf::v2::internal::ControlMessageViewImpl;
    using exasol::udf::v2::third_party::flatbuffers::FlatBufferBuilder;

    const auto decode = [](FlatBufferBuilder& builder) {
        const std::vector<std::uint8_t> encoded(builder.GetBufferPointer(),
                                                builder.GetBufferPointer() + builder.GetSize());
        auto decoded = protocol::DecodedFrame::decode(encoded);
        if (!decoded)
        {
            return std::shared_ptr<const protocol::DecodedFrame>{};
        }
        return std::make_shared<const protocol::DecodedFrame>(std::move(*decoded));
    };

    FlatBufferBuilder builder;
    const auto string_payload = protocol::CreateStringPayload(builder);
    const auto binary_payload = protocol::CreateBinaryPayload(builder);
    const auto missing_value  = protocol::CreatePayload(builder, 0);
    const auto missing_string =
        protocol::CreatePayload(builder, builder.CreateString("string"),
                                protocol::PayloadValue_StringPayload, string_payload.Union());
    const auto missing_binary =
        protocol::CreatePayload(builder, builder.CreateString("binary"),
                                protocol::PayloadValue_BinaryPayload, binary_payload.Union());
    const auto payload_vector = builder.CreateVector(
        std::vector<exasol::udf::v2::third_party::flatbuffers::Offset<protocol::Payload>>{
            missing_value, missing_string, missing_binary});
    const auto payloads  = protocol::CreatePayloads(builder, payload_vector);
    const auto open_call = protocol::CreateOpenCall(builder);
    const auto control   = protocol::CreateControlMessage(
        builder, payloads, 0, 0, 0, 0, protocol::ControlMessageValue_OpenCall, open_call.Union());
    const auto frame = create_frame(builder, 4, control);
    builder.Finish(frame);

    const auto decoded_frame = decode(builder);
    ASSERT_NE(decoded_frame, nullptr);
    const CallMessageViewImpl call_view(decoded_frame);
    const ControlMessageViewImpl control_view(decoded_frame);

    const auto call_payloads = call_view.payloads();
    ASSERT_NE(call_payloads, nullptr);
    EXPECT_EQ(call_payloads->size(), 3);
    EXPECT_FALSE(call_payloads->at(3));
    const auto absent_value = call_payloads->at(0);
    ASSERT_NE(absent_value, nullptr);
    EXPECT_FALSE(absent_value->name());
    EXPECT_FALSE(absent_value->value());

    const auto missing_string_value = call_payloads->at(1)->value();
    ASSERT_NE(missing_string_value, nullptr);
    EXPECT_EQ(missing_string_value->type(), PayloadType::String);
    EXPECT_FALSE(missing_string_value->string_value());
    EXPECT_FALSE(missing_string_value->binary_value());

    const auto missing_binary_value = call_payloads->at(2)->value();
    ASSERT_NE(missing_binary_value, nullptr);
    EXPECT_EQ(missing_binary_value->type(), PayloadType::Binary);
    EXPECT_FALSE(missing_binary_value->binary_value());
    EXPECT_FALSE(missing_binary_value->string_value());

    const auto control_payloads = control_view.payloads();
    ASSERT_NE(control_payloads, nullptr);
    EXPECT_EQ(control_payloads->size(), 3);
    EXPECT_FALSE(control_view.server_capabilities());
    EXPECT_FALSE(control_view.keep_alive());
    EXPECT_FALSE(control_view.close_connection());

    FlatBufferBuilder empty_payloads_builder;
    const auto empty_payloads = protocol::CreatePayloads(empty_payloads_builder);
    const auto empty_control =
        protocol::CreateControlMessage(empty_payloads_builder, empty_payloads);
    const auto empty_frame = create_frame(empty_payloads_builder, 4, empty_control);
    empty_payloads_builder.Finish(empty_frame);
    const auto empty_decoded_frame = decode(empty_payloads_builder);
    ASSERT_NE(empty_decoded_frame, nullptr);
    const auto empty_view = CallMessageViewImpl(empty_decoded_frame).payloads();
    ASSERT_NE(empty_view, nullptr);
    EXPECT_EQ(empty_view->size(), 0);
    EXPECT_FALSE(empty_view->at(0));
}
