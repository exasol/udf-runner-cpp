#include <exasol/udf/v2/internal/record_batch_size_calculator.hpp>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace exasol::udf::v2::internal
{

TEST(RecordBatchSizeCalculatorTest, CountsFixedWidthValues)
{
    arrow::Int64Builder int_builder;
    ASSERT_TRUE(int_builder.AppendValues({1, 2, 3}).ok());
    std::shared_ptr<arrow::Array> int_array;
    ASSERT_TRUE(int_builder.Finish(&int_array).ok());

    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("int", arrow::int64())}), 3, {int_array});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 8);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 1), 8);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 2), 8);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 24);
}

TEST(RecordBatchSizeCalculatorTest, CountsBooleanValues)
{
    arrow::BooleanBuilder bool_builder;
    ASSERT_TRUE(bool_builder.AppendValues(std::vector<bool>{true, false, true}).ok());
    std::shared_ptr<arrow::Array> bool_array;
    ASSERT_TRUE(bool_builder.Finish(&bool_array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("bool", arrow::boolean())}), 3, {bool_array});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 1);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 1), 1);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 2), 1);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 3);
}

TEST(RecordBatchSizeCalculatorTest, CountsStringPayloadBytes)
{
    arrow::StringBuilder string_builder;
    ASSERT_TRUE(string_builder.Append("x").ok());
    ASSERT_TRUE(string_builder.AppendNull().ok());
    ASSERT_TRUE(string_builder.Append("").ok());
    std::shared_ptr<arrow::Array> string_array;
    ASSERT_TRUE(string_builder.Finish(&string_array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("string", arrow::utf8())}), 3, {string_array});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 1);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 1), 0);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 2), 0);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 1);
}

TEST(RecordBatchSizeCalculatorTest, ExcludesArrowMetadataBytes)
{
    arrow::StringBuilder string_builder;
    ASSERT_TRUE(string_builder.Append("").ok());
    ASSERT_TRUE(string_builder.AppendNull().ok());
    std::shared_ptr<arrow::Array> string_array;
    ASSERT_TRUE(string_builder.Finish(&string_array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("string", arrow::utf8())}), 2, {string_array});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 0);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 1), 0);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 0);
}

TEST(RecordBatchSizeCalculatorTest, RejectsDictionaryTypes)
{
    arrow::Int8Builder index_builder;
    ASSERT_TRUE(index_builder.Append(0).ok());
    std::shared_ptr<arrow::Array> indices;
    ASSERT_TRUE(index_builder.Finish(&indices).ok());

    arrow::StringBuilder dictionary_builder;
    ASSERT_TRUE(dictionary_builder.Append("a").ok());
    std::shared_ptr<arrow::Array> dictionary;
    ASSERT_TRUE(dictionary_builder.Finish(&dictionary).ok());

    const auto dictionary_type = arrow::dictionary(arrow::int8(), arrow::utf8());
    const auto dictionary_array =
        arrow::DictionaryArray::FromArrays(dictionary_type, indices, dictionary);
    ASSERT_TRUE(dictionary_array.ok());
    const auto batch =
        arrow::RecordBatch::Make(arrow::schema({arrow::field("value", dictionary_type)}), 1,
                                 {dictionary_array.ValueOrDie()});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_THROW(static_cast<void>(calculator.calculate_row_value_size_bytes(*batch, 0)),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(calculator.calculate_batch_value_size_bytes(*batch)),
                 std::invalid_argument);
}

TEST(RecordBatchSizeCalculatorTest, CountsBinaryPayloadBytes)
{
    arrow::BinaryBuilder binary_builder;
    ASSERT_TRUE(binary_builder.Append("xy").ok());
    std::shared_ptr<arrow::Array> binary_array;
    ASSERT_TRUE(binary_builder.Finish(&binary_array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("binary", arrow::binary())}), 1, {std::move(binary_array)});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 2);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 2);
}

TEST(RecordBatchSizeCalculatorTest, CountsLargeStringPayloadBytes)
{
    arrow::LargeStringBuilder large_string_builder;
    ASSERT_TRUE(large_string_builder.Append("long").ok());
    std::shared_ptr<arrow::Array> large_string_array;
    ASSERT_TRUE(large_string_builder.Finish(&large_string_array).ok());
    const auto batch =
        arrow::RecordBatch::Make(arrow::schema({arrow::field("large_string", arrow::large_utf8())}),
                                 1, {std::move(large_string_array)});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 4);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 4);
}

TEST(RecordBatchSizeCalculatorTest, CountsLargeBinaryPayloadBytes)
{
    arrow::LargeBinaryBuilder large_binary_builder;
    ASSERT_TRUE(large_binary_builder.Append("z").ok());
    std::shared_ptr<arrow::Array> large_binary_array;
    ASSERT_TRUE(large_binary_builder.Finish(&large_binary_array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("large_binary", arrow::large_binary())}), 1,
        {std::move(large_binary_array)});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 1);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 1);
}

TEST(RecordBatchSizeCalculatorTest, IncludesBinaryBufferBytesForNullRows)
{
    const std::array<std::int32_t, 3> offsets = {0, 1, 4};
    const auto offset_buffer                  = arrow::Buffer::FromString(
        std::string(reinterpret_cast<const char*>(offsets.data()), sizeof(offsets)));
    const auto validity_buffer = arrow::Buffer::FromString(std::string(1, '\x01'));
    const auto value_buffer    = arrow::Buffer::FromString("abcd");
    const auto data  = arrow::ArrayData::Make(arrow::binary(), 2,
                                              {validity_buffer, offset_buffer, value_buffer}, 1);
    const auto array = arrow::MakeArray(data);
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::binary())}), 2, {array});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 1);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 1), 3);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 4);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0) +
                  calculator.calculate_row_value_size_bytes(*batch, 1),
              calculator.calculate_batch_value_size_bytes(*batch));
}

TEST(RecordBatchSizeCalculatorTest, IncludesFixedWidthBufferSlotsForNullRows)
{
    arrow::Int32Builder builder;
    ASSERT_TRUE(builder.AppendNull().ok());
    ASSERT_TRUE(builder.Append(7).ok());
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(builder.Finish(&array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::int32())}), 2, {std::move(array)});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 4);
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 1), 4);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 8);
}

TEST(RecordBatchSizeCalculatorTest, EmptySchemaHasNoRowValueCost)
{
    const auto batch = arrow::RecordBatch::Make(arrow::schema({}), 1,
                                                std::vector<std::shared_ptr<arrow::Array>>{});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, 0), 0);
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 0);
}

TEST(RecordBatchSizeCalculatorTest, NullArrayRowsHaveNoValueCost)
{
    arrow::NullBuilder builder;
    ASSERT_TRUE(builder.AppendNulls(3).ok());
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(builder.Finish(&array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::null())}), 3, {std::move(array)});

    const ArrowRecordBatchSizeCalculator calculator;
    for (auto row = std::int64_t{0}; row < batch->num_rows(); ++row)
    {
        EXPECT_EQ(calculator.calculate_row_value_size_bytes(*batch, row), 0);
    }
    EXPECT_EQ(calculator.calculate_batch_value_size_bytes(*batch), 0);
}

TEST(RecordBatchSizeCalculatorTest, RejectsRowsOutsideTheBatch)
{
    arrow::Int64Builder builder;
    ASSERT_TRUE(builder.Append(1).ok());
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(builder.Finish(&array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::int64())}), 1, {std::move(array)});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_DEATH(static_cast<void>(calculator.calculate_row_value_size_bytes(*batch, -1)), ".*");
    EXPECT_DEATH(static_cast<void>(calculator.calculate_row_value_size_bytes(*batch, 1)), ".*");
}

TEST(RecordBatchSizeCalculatorTest, RejectsNestedValues)
{
    auto child_builder = std::make_shared<arrow::Int64Builder>();
    arrow::ListBuilder list_builder(arrow::default_memory_pool(), child_builder);
    ASSERT_TRUE(list_builder.Append().ok());
    ASSERT_TRUE(child_builder->Append(1).ok());
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(list_builder.Finish(&array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::list(arrow::int64()))}), 1, {std::move(array)});

    const ArrowRecordBatchSizeCalculator calculator;
    EXPECT_THROW(static_cast<void>(calculator.calculate_row_value_size_bytes(*batch, 0)),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(calculator.calculate_batch_value_size_bytes(*batch)),
                 std::invalid_argument);
}

} // namespace exasol::udf::v2::internal
