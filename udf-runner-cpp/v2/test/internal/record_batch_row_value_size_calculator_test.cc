#include <exasol/udf/v2/internal/record_batch_row_value_size_calculator.hpp>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace exasol::udf::v2::internal
{

namespace
{

    template <typename IndexBuilder>
    void expect_dictionary_value_size()
    {
        IndexBuilder index_builder;
        ASSERT_TRUE(index_builder.Append(0).ok());
        std::shared_ptr<arrow::Array> indices;
        ASSERT_TRUE(index_builder.Finish(&indices).ok());

        arrow::StringBuilder dictionary_builder;
        ASSERT_TRUE(dictionary_builder.Append("value").ok());
        std::shared_ptr<arrow::Array> dictionary;
        ASSERT_TRUE(dictionary_builder.Finish(&dictionary).ok());

        const auto dictionary_type = arrow::dictionary(indices->type(), arrow::utf8());
        const auto dictionary_array =
            arrow::DictionaryArray::FromArrays(dictionary_type, indices, dictionary);
        ASSERT_TRUE(dictionary_array.ok());
        const auto batch =
            arrow::RecordBatch::Make(arrow::schema({arrow::field("value", dictionary_type)}), 1,
                                     {dictionary_array.ValueOrDie()});

        EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 0), 9);
    }

} // namespace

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

TEST(RecordBatchRowValueSizeCalculatorTest, SupportsEveryIntegerDictionaryIndexType)
{
    expect_dictionary_value_size<arrow::Int8Builder>();
    expect_dictionary_value_size<arrow::UInt8Builder>();
    expect_dictionary_value_size<arrow::Int16Builder>();
    expect_dictionary_value_size<arrow::UInt16Builder>();
    expect_dictionary_value_size<arrow::Int32Builder>();
    expect_dictionary_value_size<arrow::UInt32Builder>();
    expect_dictionary_value_size<arrow::Int64Builder>();
    expect_dictionary_value_size<arrow::UInt64Builder>();
}

TEST(RecordBatchRowValueSizeCalculatorTest, CountsBinaryAndLargeStringPayloads)
{
    arrow::BinaryBuilder binary_builder;
    ASSERT_TRUE(binary_builder.Append("xy").ok());
    std::shared_ptr<arrow::Array> binary_array;
    ASSERT_TRUE(binary_builder.Finish(&binary_array).ok());

    arrow::LargeStringBuilder large_string_builder;
    ASSERT_TRUE(large_string_builder.Append("long").ok());
    std::shared_ptr<arrow::Array> large_string_array;
    ASSERT_TRUE(large_string_builder.Finish(&large_string_array).ok());

    arrow::LargeBinaryBuilder large_binary_builder;
    ASSERT_TRUE(large_binary_builder.Append("z").ok());
    std::shared_ptr<arrow::Array> large_binary_array;
    ASSERT_TRUE(large_binary_builder.Finish(&large_binary_array).ok());

    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("binary", arrow::binary()),
                       arrow::field("large_string", arrow::large_utf8()),
                       arrow::field("large_binary", arrow::large_binary())}),
        1, {std::move(binary_array), std::move(large_string_array), std::move(large_binary_array)});

    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 0), 19);
}

TEST(RecordBatchRowValueSizeCalculatorTest, NullDictionaryEntryHasNoValueCost)
{
    arrow::Int8Builder index_builder;
    ASSERT_TRUE(index_builder.Append(0).ok());
    std::shared_ptr<arrow::Array> indices;
    ASSERT_TRUE(index_builder.Finish(&indices).ok());

    arrow::StringBuilder dictionary_builder;
    ASSERT_TRUE(dictionary_builder.AppendNull().ok());
    std::shared_ptr<arrow::Array> dictionary;
    ASSERT_TRUE(dictionary_builder.Finish(&dictionary).ok());

    const auto dictionary_type = arrow::dictionary(arrow::int8(), arrow::utf8());
    const auto dictionary_array =
        arrow::DictionaryArray::FromArrays(dictionary_type, indices, dictionary);
    ASSERT_TRUE(dictionary_array.ok());
    const auto batch =
        arrow::RecordBatch::Make(arrow::schema({arrow::field("value", dictionary_type)}), 1,
                                 {dictionary_array.ValueOrDie()});

    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 0), 0);
}

TEST(RecordBatchRowValueSizeCalculatorTest, EmptySchemaHasNoRowValueCost)
{
    const auto batch = arrow::RecordBatch::Make(arrow::schema({}), 1,
                                                std::vector<std::shared_ptr<arrow::Array>>{});

    EXPECT_EQ(calculate_record_batch_row_value_size_bytes(*batch, 0), 0);
    EXPECT_EQ(calculate_record_batch_value_size_bytes(*batch), 0);
}

TEST(RecordBatchRowValueSizeCalculatorTest, RejectsRowsOutsideTheBatch)
{
    arrow::Int64Builder builder;
    ASSERT_TRUE(builder.Append(1).ok());
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(builder.Finish(&array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::int64())}), 1, {std::move(array)});

    EXPECT_DEATH(static_cast<void>(calculate_record_batch_row_value_size_bytes(*batch, -1)), ".*");
    EXPECT_DEATH(static_cast<void>(calculate_record_batch_row_value_size_bytes(*batch, 1)), ".*");
}

TEST(RecordBatchRowValueSizeCalculatorTest, RejectsNestedValues)
{
    auto child_builder = std::make_shared<arrow::Int64Builder>();
    arrow::ListBuilder list_builder(arrow::default_memory_pool(), child_builder);
    ASSERT_TRUE(list_builder.Append().ok());
    ASSERT_TRUE(child_builder->Append(1).ok());
    std::shared_ptr<arrow::Array> array;
    ASSERT_TRUE(list_builder.Finish(&array).ok());
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("value", arrow::list(arrow::int64()))}), 1, {std::move(array)});

    EXPECT_DEATH(static_cast<void>(calculate_record_batch_row_value_size_bytes(*batch, 0)), ".*");
}

} // namespace exasol::udf::v2::internal
