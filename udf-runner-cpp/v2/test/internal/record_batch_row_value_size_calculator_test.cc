#include <exasol/udf/v2/internal/record_batch_row_value_size_calculator.hpp>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace exasol::udf::v2::internal
{

TEST(RecordBatchRowValueSizeCalculatorTest, CountsValuesAndStringPrefixesButNoArrowMetadata)
{
    arrow::Int64Builder int_builder;
    ASSERT_TRUE(int_builder.AppendValues({1, 2, 3}).ok());
    std::shared_ptr<arrow::Array> int_array;
    ASSERT_TRUE(int_builder.Finish(&int_array).ok());

    arrow::BooleanBuilder bool_builder;
    ASSERT_TRUE(bool_builder.AppendValues(std::vector<bool>{true, false, true}).ok());
    std::shared_ptr<arrow::Array> bool_array;
    ASSERT_TRUE(bool_builder.Finish(&bool_array).ok());

    arrow::StringBuilder string_builder;
    ASSERT_TRUE(string_builder.Append("x").ok());
    ASSERT_TRUE(string_builder.AppendNull().ok());
    ASSERT_TRUE(string_builder.Append("").ok());
    std::shared_ptr<arrow::Array> string_array;
    ASSERT_TRUE(string_builder.Finish(&string_array).ok());

    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("int", arrow::int64()), arrow::field("bool", arrow::boolean()),
                       arrow::field("string", arrow::utf8())}),
        3, {int_array, bool_array, string_array});

    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 0), 14);
    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 1), 9);
    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 2), 13);
    EXPECT_EQ(calculate_record_batch_value_size_bytes(*batch), 36);
}

TEST(RecordBatchRowValueSizeCalculatorTest, CountsNestedValuesWithoutListOffsets)
{
    auto values_builder = std::make_shared<arrow::Int64Builder>();
    arrow::ListBuilder builder(arrow::default_memory_pool(), values_builder);
    ASSERT_TRUE(builder.Append().ok());
    ASSERT_TRUE(values_builder->AppendValues({1, 2}).ok());
    ASSERT_TRUE(builder.Append().ok());
    std::shared_ptr<arrow::Array> list_array;
    ASSERT_TRUE(builder.Finish(&list_array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("values", arrow::list(arrow::int64()))}), 2, {list_array});

    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 0), 16);
    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 1), 0);
    EXPECT_EQ(calculate_record_batch_value_size_bytes(*batch), 16);
}

TEST(RecordBatchRowValueSizeCalculatorTest, CountsDictionaryValuesInsteadOfIndices)
{
    arrow::Int8Builder index_builder;
    ASSERT_TRUE(index_builder.AppendValues({0, 1}).ok());
    std::shared_ptr<arrow::Array> indices;
    ASSERT_TRUE(index_builder.Finish(&indices).ok());

    arrow::StringBuilder dictionary_builder;
    ASSERT_TRUE(dictionary_builder.Append("a").ok());
    ASSERT_TRUE(dictionary_builder.Append("long").ok());
    std::shared_ptr<arrow::Array> dictionary;
    ASSERT_TRUE(dictionary_builder.Finish(&dictionary).ok());

    const auto dictionary_array = arrow::DictionaryArray::FromArrays(
        arrow::dictionary(arrow::int8(), arrow::utf8()), indices, dictionary);
    ASSERT_TRUE(dictionary_array.ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::dictionary(arrow::int8(), arrow::utf8()))}), 2,
        {dictionary_array.ValueOrDie()});

    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 0), 5);
    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 1), 8);
    EXPECT_EQ(calculate_record_batch_value_size_bytes(*batch), 13);
}

} // namespace exasol::udf::v2::internal
