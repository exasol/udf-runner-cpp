# Arrow Batch Ownership

## Purpose and boundary

This design addresses [issue #117](https://github.com/exasol/udf-runner-cpp/issues/117).

`ArrowArrayWrapper` and `RecordBatchWrapper` keep the allocator used for Arrow
buffers alive until those buffers can be released. Both are move-only.
`ArrowArrayWrapper` owns the Arrow C Data Interface representation;
`RecordBatchWrapper` owns the Arrow C++ representation. Conversion moves the
retained releaser with the data, so the source wrapper does not release data
still used by the destination.

Worker-facing message interfaces pass `interface::ArrowArrayWrapper` by value
and `interface::ArrowSchemaPtr` for schemas. The `internal::RecordBatch` value
in `call_message_builder_impl.hpp` continues to hold the array and
`is_end_of_group` metadata; its array member is an `ArrowArrayWrapper` value.
`interface::ArrowSchemaPtr` retains its existing release-aware ownership.

`ArrowArrayWrapper` exposes no Arrow C++ types. The opt-in `arrow_bridge`
module owns `RecordBatchWrapper` and provides free functions for C/C++
conversion. `Context`, `Call`, message builders, and message views expose only
project-owned types and the Arrow C Data Interface. Schema and record-batch
sequencing follows the [data-stream protocol](../protocol/low_level/data_stream.md).

## Ownership contract

`ArrowArrayWrapper` stores `ArrowArray` by value and an optional
`std::shared_ptr<MessageBufferReleaser>`. The project-owned
[`MessageBufferReleaser` interface](allocator_pool_design.md#allocator-interfaces-and-buffer-release)
keeps a non-global allocator alive. The wrapper does not call
`MessageBufferReleaser::Free`; its use of this pointer is limited to retaining
the allocator until the array is released. For a live array, a null shared
pointer is valid only for a global-lifetime allocator, whose lifetime the pool
guarantees independently. The wrapper exposes no `arrow::MemoryPool` handle or
Arrow C++ header.

`ArrowArrayWrapper` calls `array_.release(&array_)` whenever the callback is
present, even when `releaser_` is empty for a global-lifetime allocator. It
then drops `releaser_` if present. Copying is disabled. Moving transfers the C
struct contents and releaser and clears the source `release` callback. Move
assignment releases the destination's old array before replacing its old
releaser. Only the bridge can access the underlying `ArrowArray*`; this prevents
callers from importing the C array without transferring its retained releaser.
The bridge extracts the releaser only after Arrow has consumed the C array. It
attaches a releaser to an exported array only after export succeeds.

`RecordBatchWrapper` stores a `std::shared_ptr<arrow::RecordBatch>` and the same
optional retained releaser. It destroys the batch before dropping the releaser,
including during move assignment. `record_batch()` returns a borrowed
`const arrow::RecordBatch&` for non-shared access to the data. This means the record batch acquired this way is only valid as long the `RecordBatchWrapper` is alive.
The stored batch is non-null while the wrapper holds a value. When a dedicated
allocator is retained, construction transfers the sole batch owner into the
wrapper; no external shared copy may outlive it.
`shared_record_batch()` returns a shared pointer only when the retained releaser
is null; otherwise it returns an `arrow::Status::Invalid` error because a shared
batch could outlive its dedicated allocator.
Callers to `record_batch()`  do not retain columns, buffers, or other views of a pool-backed batch beyond the wrapper's lifetime.
Arrow memory-pool operations remain inside the opt-in bridge. Arrow C++ buffers
allocated through [`arrow::AllocateBuffer`](https://arrow.apache.org/docs/cpp/api/memory.html#_CPPv414AllocateBufferK7int64_tP10MemoryPool)
use a [`PoolBuffer` that stores a non-owning `arrow::MemoryPool*`](https://github.com/apache/arrow/blob/77a3a4aaa68c38bcf5ed692ce3fdae99e4a834ac/cpp/src/arrow/memory_pool.cc#L909)
and calls its `Free` method when destroyed. The
[`AllocateBuffer` implementation](https://github.com/apache/arrow/blob/446167169a0dc547e00e1bc29f417a40c0ca267a/cpp/src/arrow/memory_pool.cc#L1013)
passes the pool pointer to `PoolBuffer`. The Arrow C++ batch and its buffers do
not own the pool, so the wrapper retains the releaser until after they are
destroyed.

```mermaid
flowchart LR
    C[ArrowArrayWrapper<br/>ArrowArray + retained MessageBufferReleaser] -->|free import_record_batch<br/>move C array and releaser| B[RecordBatchWrapper<br/>RecordBatch + retained MessageBufferReleaser]
    B -->|free export_record_batch<br/>move releaser| C
    C -->|destruction: release array, then drop releaser| D[Buffers reclaimed]
    B -->|destruction: destroy batch, then drop releaser| D
```

The following sketch shows the ownership shape and the public conversion
boundary. It omits constructor and move implementations, which preserve the
release and destruction order above. `MessageBufferReleaser` is defined in the
allocator pool design. The bridge-private `ArrowArrayAccess` is the only friend
of the core wrapper and is defined in the bridge implementation, which alone
uses Arrow C++ types.

```cpp
namespace exasol::udf::v2::arrow_bridge {
class ArrowArrayAccess;
}

namespace exasol::udf::v2::interface {

class ArrowArrayWrapper {
public:
    ArrowArrayWrapper() = default;
    ArrowArrayWrapper(ArrowArray&& array, std::shared_ptr<MessageBufferReleaser> releaser);
    ArrowArrayWrapper(const ArrowArrayWrapper&) = delete;
    ArrowArrayWrapper(ArrowArrayWrapper&&) noexcept;
    ArrowArrayWrapper& operator=(ArrowArrayWrapper&&) noexcept;
    ~ArrowArrayWrapper(); // release array_ before releaser_

private:
    friend class arrow_bridge::ArrowArrayAccess;

    ArrowArray* array() noexcept { return &array_; }
    std::shared_ptr<MessageBufferReleaser> take_releaser() && noexcept; // requires null release
    void attach_releaser(std::shared_ptr<MessageBufferReleaser> releaser) noexcept;

    std::shared_ptr<MessageBufferReleaser> releaser_;
    ArrowArray array_{};
};

} // namespace exasol::udf::v2::interface

namespace exasol::udf::v2::arrow_bridge {

class RecordBatchWrapper;
arrow::Result<interface::ArrowArrayWrapper> export_record_batch(
    RecordBatchWrapper&& batch);

class RecordBatchWrapper {
public:
    RecordBatchWrapper(std::shared_ptr<arrow::RecordBatch>&& batch,
                       std::shared_ptr<interface::MessageBufferReleaser> releaser = {});
    RecordBatchWrapper(const RecordBatchWrapper&) = delete;
    RecordBatchWrapper(RecordBatchWrapper&&) noexcept;
    RecordBatchWrapper& operator=(RecordBatchWrapper&&) noexcept;

    const arrow::RecordBatch& record_batch() const noexcept { return *batch_; }
    arrow::Result<std::shared_ptr<arrow::RecordBatch>> shared_record_batch() const;

private:
    friend arrow::Result<interface::ArrowArrayWrapper> export_record_batch(
        RecordBatchWrapper&& batch);
    std::shared_ptr<interface::MessageBufferReleaser> releaser_;
    std::shared_ptr<arrow::RecordBatch> batch_; // destroyed before releaser_
};

arrow::Result<RecordBatchWrapper> import_record_batch(
    interface::ArrowArrayWrapper&& array, std::shared_ptr<arrow::Schema> schema);

} // namespace exasol::udf::v2::arrow_bridge
```

## Conversion and failure

The caller imports the direction's `ArrowSchemaPtr` once and keeps the
resulting `std::shared_ptr<arrow::Schema>` for later batches.
`arrow_bridge::import_record_batch(std::move(array), schema)` passes the C array
through bridge-private `ArrowArrayAccess` to `arrow::ImportRecordBatch`. Arrow
moves the C array contents into the resulting record batch. On success, the
source array's `release` is null and its retained releaser moves to
`RecordBatchWrapper`; destroying the source cannot release the imported array
or allocator.

`arrow_bridge::export_record_batch(std::move(batch))` calls
`arrow::ExportRecordBatch` with `batch.record_batch()` and the destination C
array obtained through `ArrowArrayAccess`. On success, the retained releaser
moves to the returned `ArrowArrayWrapper` through the bridge's access to
`RecordBatchWrapper` and the private `ArrowArrayWrapper::attach_releaser()`.
The exported C array retains the batch data until its release callback runs.
The outgoing schema, when needed, is exported and owned separately as
`ArrowSchemaPtr`.

A failed import or export returns an Arrow error. The source retains its releaser
until Arrow's operation has finished and any still-owned C array or C++
batch has been released. A failed import may consume the C array; cleanup
checks its `release` callback rather than assuming the array remains live. A
failed export releases any partially populated destination array while the
source batch and releaser still exist. Neither path releases an allocator early
or calls an array's release callback twice.

The [Arrow C++ C interface](https://arrow.apache.org/docs/cpp/api/c_abi.html)
defines the `ImportRecordBatch` consumption and `ExportRecordBatch` release
contracts used here.
