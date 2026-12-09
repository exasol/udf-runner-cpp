#include <exasol/udf/v2/arrow_bridge/record_batch_access.hpp>
#include <exasol/udf/v2/arrow_bridge/record_batch_wrapper.hpp>

#include <arrow/c/bridge.h>
#include <gtest/gtest.h>

#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace exasol::udf::v2
{
namespace
{
    struct State
    {
        int releases                       = 0;
        int releaser_destructions          = 0;
        int free_calls                     = 0;
        bool released_while_releaser_alive = false;
        bool batch_destroyed_with_releaser = false;
    };

    class TrackingReleaser final : public interface::MessageBufferReleaser
    {
    public:
        explicit TrackingReleaser(State& state) : state_(state)
        {
        }
        TrackingReleaser(const TrackingReleaser&)            = delete;
        TrackingReleaser& operator=(const TrackingReleaser&) = delete;
        TrackingReleaser(TrackingReleaser&&)                 = delete;
        TrackingReleaser& operator=(TrackingReleaser&&)      = delete;
        ~TrackingReleaser() override
        {
            ++state_.releaser_destructions;
        }
        void Free(std::uint8_t* /*buffer*/,
                  std::int64_t /*size*/,
                  std::int64_t /*alignment*/) override
        {
            ++state_.free_calls;
        }

    private:
        State& state_;
    };

    void release_array(ArrowArray* array)
    {
        auto& state = *static_cast<State*>(array->private_data);
        ++state.releases;
        state.released_while_releaser_alive = state.releaser_destructions == 0;
        array->release                      = nullptr;
    }

    static_assert(!std::is_copy_constructible_v<interface::ArrowArrayWrapper>);
    static_assert(!std::is_copy_constructible_v<arrow_bridge::RecordBatchWrapper>);

    TEST(ArrowArrayWrapperTest, ReleasesBeforeDroppingDedicatedReleaser)
    {
        State state;
        ArrowArray raw{};
        raw.private_data = &state;
        raw.release      = release_array;
        {
            interface::ArrowArrayWrapper owner(std::move(raw), // NOLINT(performance-move-const-arg)
                                               std::make_shared<TrackingReleaser>(state));
            // The constructor transfers ownership and clears the source array.
            EXPECT_EQ(raw.release, nullptr); // NOLINT(bugprone-use-after-move)
        }
        EXPECT_EQ(state.releases, 1);
        EXPECT_TRUE(state.released_while_releaser_alive);
        EXPECT_EQ(state.releaser_destructions, 1);
        EXPECT_EQ(state.free_calls, 0);
    }

    TEST(ArrowArrayWrapperTest, MoveAssignmentReleasesOldArrayFirst)
    {
        State old_state;
        State new_state;
        ArrowArray old_array{};
        old_array.private_data = &old_state;
        old_array.release      = release_array;
        ArrowArray new_array{};
        new_array.private_data = &new_state;
        new_array.release      = release_array;
        {
            interface::ArrowArrayWrapper old_owner(
                std::move(old_array), // NOLINT(performance-move-const-arg)
                std::make_shared<TrackingReleaser>(old_state));
            interface::ArrowArrayWrapper new_owner(
                std::move(new_array), // NOLINT(performance-move-const-arg)
                std::make_shared<TrackingReleaser>(new_state));
            old_owner = std::move(new_owner);
            EXPECT_EQ(old_state.releases, 1);
            EXPECT_TRUE(old_state.released_while_releaser_alive);
            EXPECT_EQ(old_state.releaser_destructions, 1);
            EXPECT_EQ(new_state.releases, 0);
        }
        EXPECT_EQ(new_state.releases, 1);
        EXPECT_EQ(new_state.releaser_destructions, 1);
    }

    TEST(ArrowArrayWrapperTest, ReleasesArrayWithoutRetainedReleaser)
    {
        State state;
        ArrowArray raw{};
        raw.private_data = &state;
        raw.release      = release_array;
        {
            interface::ArrowArrayWrapper owner(
                std::move(raw)); // NOLINT(performance-move-const-arg)
        }
        EXPECT_EQ(state.releases, 1);
    }

    TEST(ArrowBridgeTest, RoundTripsBatchAndRetainsReleaser)
    {
        State state;
        arrow::Int64Builder builder;
        ASSERT_TRUE(builder.Append(7).ok());
        std::shared_ptr<arrow::Array> values;
        ASSERT_TRUE(builder.Finish(&values).ok());
        auto schema = arrow::schema({arrow::field("id", arrow::int64())});
        auto batch  = arrow::RecordBatch::Make(schema, 1, {values});
        ArrowArray raw{};
        ASSERT_TRUE(arrow::ExportRecordBatch(*batch, &raw).ok());
        interface::ArrowArrayWrapper array(std::move(raw), // NOLINT(performance-move-const-arg)
                                           std::make_shared<TrackingReleaser>(state));
        auto imported = arrow_bridge::import_record_batch(std::move(array), schema);
        ASSERT_TRUE(imported.ok()) << imported.status().ToString();
        EXPECT_FALSE(imported.ValueOrDie().shared_record_batch().ok());
        EXPECT_EQ(arrow_bridge::RecordBatchAccess::record_batch(imported.ValueOrDie()).num_rows(),
                  1);
        auto exported = arrow_bridge::export_record_batch(std::move(imported.ValueOrDie()));
        ASSERT_TRUE(exported.ok()) << exported.status().ToString();
        EXPECT_EQ(state.releaser_destructions, 0);
        exported = interface::ArrowArrayWrapper{};
        EXPECT_EQ(state.releaser_destructions, 1);
    }

    TEST(ArrowBridgeTest, GlobalLifetimeBatchCanBeShared)
    {
        auto schema = arrow::schema({});
        auto batch =
            arrow::RecordBatch::Make(schema, 0, std::vector<std::shared_ptr<arrow::Array>>{});
        arrow_bridge::RecordBatchWrapper owner(std::move(batch));
        EXPECT_TRUE(owner.shared_record_batch().ok());
    }

    TEST(ArrowBridgeTest, MoveAssignmentDestroysOldBatchBeforeReleaser)
    {
        State old_state;
        State new_state;
        const auto make_tracked_batch = [](State& state) {
            auto batch = arrow::RecordBatch::Make(arrow::schema({}), 0,
                                                  std::vector<std::shared_ptr<arrow::Array>>{});
            auto* raw  = batch.get();
            return std::shared_ptr<arrow::RecordBatch>(
                raw, [batch = std::move(batch), &state](arrow::RecordBatch*) mutable {
                    state.batch_destroyed_with_releaser = state.releaser_destructions == 0;
                    batch.reset();
                });
        };
        {
            arrow_bridge::RecordBatchWrapper old_owner(
                make_tracked_batch(old_state), std::make_shared<TrackingReleaser>(old_state));
            arrow_bridge::RecordBatchWrapper new_owner(
                make_tracked_batch(new_state), std::make_shared<TrackingReleaser>(new_state));
            old_owner = std::move(new_owner);
            EXPECT_TRUE(old_state.batch_destroyed_with_releaser);
            EXPECT_EQ(old_state.releaser_destructions, 1);
            EXPECT_EQ(new_state.releaser_destructions, 0);
        }
        EXPECT_TRUE(new_state.batch_destroyed_with_releaser);
        EXPECT_EQ(new_state.releaser_destructions, 1);
    }

    TEST(ArrowBridgeTest, FailedExportKeepsBatchAndReleaserUntilOwnerDies)
    {
        State state;
        arrow::Int64Builder builder;
        ASSERT_TRUE(builder.Append(7).ok());
        std::shared_ptr<arrow::Array> values;
        ASSERT_TRUE(builder.Finish(&values).ok());
        auto schema = arrow::schema({arrow::field("id", arrow::int64())});
        auto batch  = arrow::RecordBatch::Make(schema, 2, {values});
        {
            arrow_bridge::RecordBatchWrapper owner(std::move(batch),
                                                   std::make_shared<TrackingReleaser>(state));
            auto exported = arrow_bridge::export_record_batch(std::move(owner));
            EXPECT_FALSE(exported.ok());
            // A failed export leaves the rvalue-reference argument untouched.
            // NOLINTBEGIN(bugprone-use-after-move)
            EXPECT_EQ(arrow_bridge::RecordBatchAccess::record_batch(owner).num_rows(), 2);
            // NOLINTEND(bugprone-use-after-move)
            EXPECT_EQ(state.releaser_destructions, 0);
        }
        EXPECT_EQ(state.releaser_destructions, 1);
    }

    TEST(ArrowBridgeTest, FailedImportKeepsArrayAndReleaserUntilCleanup)
    {
        State state;
        ArrowArray raw{};
        raw.private_data = &state;
        raw.release      = release_array;
        {
            interface::ArrowArrayWrapper array(std::move(raw), // NOLINT(performance-move-const-arg)
                                               std::make_shared<TrackingReleaser>(state));
            auto imported = arrow_bridge::import_record_batch(std::move(array), arrow::schema({}));
            EXPECT_FALSE(imported.ok());
            EXPECT_EQ(state.releaser_destructions, 0);
        }
        EXPECT_EQ(state.releases, 1);
        EXPECT_EQ(state.releaser_destructions, 1);
    }
} // namespace
} // namespace exasol::udf::v2
