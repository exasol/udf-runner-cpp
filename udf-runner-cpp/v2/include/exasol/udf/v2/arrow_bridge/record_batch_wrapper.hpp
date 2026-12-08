#pragma once

#include <exasol/udf/v2/arrow_bridge/arrow_array_wrapper.hpp>

#include <arrow/api.h>

#include <memory>

namespace exasol::udf::v2::arrow_bridge
{

class RecordBatchWrapper;
arrow::Result<interface::ArrowArrayWrapper> export_record_batch(RecordBatchWrapper&& batch);

class RecordBatchWrapper
{
public:
    explicit RecordBatchWrapper(std::shared_ptr<arrow::RecordBatch>&& batch,
                                std::shared_ptr<interface::MessageBufferReleaser> releaser = {});
    RecordBatchWrapper(const RecordBatchWrapper&)            = delete;
    RecordBatchWrapper& operator=(const RecordBatchWrapper&) = delete;
    RecordBatchWrapper(RecordBatchWrapper&& other) noexcept;
    RecordBatchWrapper& operator=(RecordBatchWrapper&& other) noexcept;
    ~RecordBatchWrapper() = default;

    /// The wrapper must not be destroyed while the returned reference is in use.
    [[nodiscard]] const arrow::RecordBatch& record_batch() const noexcept
    {
        return *batch_;
    }
    /// Can only be used when the batch uses Arrow's global default memory pool.
    [[nodiscard]] arrow::Result<std::shared_ptr<arrow::RecordBatch>> shared_record_batch() const;

private:
    friend arrow::Result<interface::ArrowArrayWrapper> export_record_batch(RecordBatchWrapper&&);
    std::shared_ptr<interface::MessageBufferReleaser> releaser_;
    std::shared_ptr<arrow::RecordBatch> batch_;
};

arrow::Result<RecordBatchWrapper> import_record_batch(interface::ArrowArrayWrapper&& array,
                                                      std::shared_ptr<arrow::Schema> schema);

} // namespace exasol::udf::v2::arrow_bridge
