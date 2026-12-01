#include <exasol/udf/v2/arrow_bridge/record_batch_wrapper.hpp>

#include <exasol/udf/v2/assert.hpp>

#include <arrow/c/bridge.h>

#include <utility>

namespace exasol::udf::v2::arrow_bridge
{

class ArrowArrayAccess
{
public:
    static ArrowArray* array(interface::ArrowArrayWrapper& owner) noexcept
    {
        return owner.array();
    }

    static std::shared_ptr<interface::MessageBufferReleaser> take_releaser(
        interface::ArrowArrayWrapper&& owner) noexcept
    {
        EXASOL_UDF_ASSERT(owner.array()->release == nullptr);
        return std::move(owner).take_releaser();
    }

    static void attach_releaser(interface::ArrowArrayWrapper& owner,
                                std::shared_ptr<interface::MessageBufferReleaser> releaser) noexcept
    {
        owner.attach_releaser(std::move(releaser));
    }
};

RecordBatchWrapper::RecordBatchWrapper(std::shared_ptr<arrow::RecordBatch>&& batch,
                                       std::shared_ptr<interface::MessageBufferReleaser> releaser)
    : releaser_(std::move(releaser)), batch_(std::move(batch))
{
    EXASOL_UDF_ASSERT(batch_ != nullptr);
    EXASOL_UDF_ASSERT(releaser_ == nullptr || batch_.use_count() == 1);
}

RecordBatchWrapper::RecordBatchWrapper(RecordBatchWrapper&& other) noexcept
    : releaser_(std::move(other.releaser_)), batch_(std::move(other.batch_))
{
}

RecordBatchWrapper& RecordBatchWrapper::operator=(RecordBatchWrapper&& other) noexcept
{
    if (this != &other)
    {
        batch_.reset();
        releaser_.reset();
        releaser_ = std::move(other.releaser_);
        batch_    = std::move(other.batch_);
    }
    return *this;
}

arrow::Result<std::shared_ptr<arrow::RecordBatch>> RecordBatchWrapper::shared_record_batch() const
{
    if (releaser_ != nullptr)
    {
        return arrow::Status::Invalid("a batch backed by a dedicated allocator cannot be shared");
    }
    return batch_;
}

arrow::Result<RecordBatchWrapper> import_record_batch(interface::ArrowArrayWrapper&& array,
                                                      std::shared_ptr<arrow::Schema> schema)
{
    auto imported = arrow::ImportRecordBatch(ArrowArrayAccess::array(array), std::move(schema));
    if (!imported.ok())
    {
        return imported.status();
    }
    return RecordBatchWrapper(std::move(imported).ValueOrDie(),
                              ArrowArrayAccess::take_releaser(std::move(array)));
}

arrow::Result<interface::ArrowArrayWrapper> export_record_batch(RecordBatchWrapper&& batch)
{
    interface::ArrowArrayWrapper exported;
    const arrow::Status status =
        arrow::ExportRecordBatch(batch.record_batch(), ArrowArrayAccess::array(exported), nullptr);
    if (!status.ok())
    {
        return status;
    }
    ArrowArrayAccess::attach_releaser(exported, std::move(batch.releaser_));
    batch.batch_.reset();
    return exported;
}

} // namespace exasol::udf::v2::arrow_bridge
