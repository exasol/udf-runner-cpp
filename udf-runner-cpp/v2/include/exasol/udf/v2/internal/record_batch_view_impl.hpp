#pragma once

#include <exasol/udf/v2/interface/message_view/record_batch_view.hpp>

namespace exasol::udf::v2::internal
{
class RecordBatchViewImpl final : public interface::RecordBatchView
{
public:
    RecordBatchViewImpl(interface::ArrowArrayWrapper array, bool is_end_of_group);
    interface::ArrowArrayWrapper take_array() && override;
    [[nodiscard]] bool is_end_of_group() const noexcept override;

private:
    interface::ArrowArrayWrapper array_;
    bool is_end_of_group_;
};
} // namespace exasol::udf::v2::internal
