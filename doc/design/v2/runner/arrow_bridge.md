# Arrow bridge

## Context and goals

### Purpose
The Arrow bridge provides opt-in conversion between the runner's Arrow C Data Interface values and Arrow C++ record batches while retaining the allocator needed by their buffers.

### Scope
The bridge owns `RecordBatchWrapper` and its conversion functions; `Context`, `Call`, builders, and views use the project-owned `ArrowArrayWrapper` and `ArrowSchemaPtr` C Data contracts without exposing Arrow C++ types.

## Constraints and strategy

### Core API boundary
`ArrowArrayWrapper` and `ArrowSchemaPtr` cross the worker-facing API through the Arrow C Data Interface, so a worker can use them without taking a dependency on Arrow C++.

### Optional Arrow C++ dependency
Only callers that use `arrow_bridge::import_record_batch()` or `export_record_batch()` accept the Arrow C++ dependency; the conversion layer remains outside `Context`, `Call`, and `ControlStream`.

## Structure

### Conversion and ownership relationships
The bridge transfers the C Data array and its retained releaser between `ArrowArrayWrapper` and `RecordBatchWrapper`, while the imported schema remains owned by the caller.

```mermaid
flowchart LR
  C[ArrowArrayWrapper<br/>ArrowArray + optional MessageBufferReleaser] -->|import_record_batch| B[RecordBatchWrapper<br/>RecordBatch + optional MessageBufferReleaser]
  B -->|export_record_batch| C
  B -->|destroy batch before releaser| R[Release buffers]
  C -->|release array before releaser| R
  S[ArrowSchemaPtr] -->|caller imports once| AS[arrow::Schema]
  AS -->|shared schema supplied to import| B
```

### Class: ArrowArrayWrapper

#### Context and goals

##### Responsibility
`interface::ArrowArrayWrapper` owns one `ArrowArray` value and retains the project releaser needed to keep dedicated allocator storage alive.

#### Constraints and strategy

##### C Data only
The wrapper exposes neither an `arrow::MemoryPool` handle nor an Arrow C++ type, and only the bridge accessor can reach its underlying `ArrowArray`.

#### Structure

##### Owned array and releaser
The wrapper's release callback governs the C Data object's lifetime, while its optional `MessageBufferReleaser` keeps non-global allocation state alive through that callback.

```mermaid
classDiagram
  class ArrowArrayWrapper
  class ArrowArray
  class MessageBufferReleaser
  ArrowArrayWrapper *-- ArrowArray : owns
  ArrowArrayWrapper o-- MessageBufferReleaser : retains when required
```

#### Interfaces

##### Move-only C++ contract
The interface makes ownership transfer explicit and releases the array before dropping its releaser.

```cpp
class ArrowArrayWrapper {
public:
    ArrowArrayWrapper() = default;
    explicit ArrowArrayWrapper(ArrowArray&& array,
                               std::shared_ptr<MessageBufferReleaser> releaser = {});
    ArrowArrayWrapper(const ArrowArrayWrapper&) = delete;
    ArrowArrayWrapper& operator=(const ArrowArrayWrapper&) = delete;
    ArrowArrayWrapper(ArrowArrayWrapper&&) noexcept;
    ArrowArrayWrapper& operator=(ArrowArrayWrapper&&) noexcept;
    ~ArrowArrayWrapper();
};
```

#### Behavior

##### Move and release
Moving transfers the C struct and releaser and clears the source release callback; destruction invokes the live array's release callback before releasing the retained releaser.

#### Cross-cutting concepts and decisions

##### Release authority
The bridge-private `ArrowArrayAccess` is the only friend that can access the underlying array, ensuring an import cannot detach C Data ownership without transferring the retained releaser.

#### Quality and risks

##### Exactly-once release
The release callback is invoked at most once because a successful move clears the source callback and move assignment first releases the destination's prior array.

### Class: RecordBatchWrapper

#### Context and goals

##### Responsibility
`arrow_bridge::RecordBatchWrapper` owns one Arrow C++ `RecordBatch` and retains the releaser for any buffers backed by a dedicated allocator.

#### Constraints and strategy

##### Dedicated allocator sharing
A batch with a retained releaser cannot be exposed through a shared pointer because another owner could outlive the allocator.

#### Structure

##### Batch and releaser relationship
`RecordBatchWrapper` destroys its batch before releasing the retained releaser, including when move assignment replaces an existing value.

```mermaid
classDiagram
  class RecordBatchWrapper
  class RecordBatch
  class MessageBufferReleaser
  RecordBatchWrapper *-- RecordBatch : owns
  RecordBatchWrapper o-- MessageBufferReleaser : retains when required
```

#### Interfaces

##### C++ contract
The wrapper is move-only, provides restricted shared access, and is the owner returned by import.

```cpp
class RecordBatchWrapper {
public:
    RecordBatchWrapper(const RecordBatchWrapper&) = delete;
    RecordBatchWrapper& operator=(const RecordBatchWrapper&) = delete;
    RecordBatchWrapper(RecordBatchWrapper&&) noexcept;
    RecordBatchWrapper& operator=(RecordBatchWrapper&&) noexcept;
    arrow::Result<std::shared_ptr<arrow::RecordBatch>> shared_record_batch() const;
};
```

#### Behavior

##### Shared batch access
`shared_record_batch()` returns an error when a releaser is retained and returns the shared batch only when its memory pool has an independent global lifetime.

#### Cross-cutting concepts and decisions

##### Memory-pool lifetime
Arrow C++ buffers hold a non-owning `arrow::MemoryPool*`; `RecordBatchWrapper` retains the corresponding releaser until after the batch releases those buffers, following the [allocator pool lifetime contract](allocator_pool.md#allocator-pool-contract-and-lifetime).

#### Quality and risks

##### Borrowed batch reference
`RecordBatchAccess::record_batch()` returns a borrowed reference that remains valid only while its `RecordBatchWrapper` is alive, and callers do not retain views beyond that lifetime.

### Class: ArrowArrayAccess

#### Context and goals

##### Responsibility
`arrow_bridge::ArrowArrayAccess` is the narrow bridge-private accessor for reading an `ArrowArray` and transferring or attaching its releaser.

#### Constraints and strategy

##### Friend isolation
The core wrapper grants friendship only to this accessor, so import/export functions do not need to expose Arrow C++ types in its header.

#### Structure

##### Accessor relationship
`ArrowArrayAccess` mediates the only ownership-sensitive path between `ArrowArrayWrapper` and Arrow's import/export functions.

```mermaid
classDiagram
  class ArrowArrayWrapper
  class ArrowArrayAccess
  ArrowArrayWrapper ..> ArrowArrayAccess : friend access
  ArrowArrayAccess ..> ArrowArray : reads or transfers
```

#### Interfaces

##### C++ contract
The accessor exposes only the array pointer and releaser transfer operations required by the conversion functions.

```cpp
class ArrowArrayAccess {
public:
    static ArrowArray* array(interface::ArrowArrayWrapper& owner) noexcept;
    static std::shared_ptr<interface::MessageBufferReleaser> take_releaser(
        interface::ArrowArrayWrapper&& owner) noexcept;
    static void attach_releaser(interface::ArrowArrayWrapper& owner,
                                std::shared_ptr<interface::MessageBufferReleaser> releaser) noexcept;
};
```

#### Behavior

##### Import and export access
Import extracts the releaser only after Arrow consumes the source array, while export attaches the releaser only after Arrow successfully populates the destination array.

#### Cross-cutting concepts and decisions

##### Arrow conversion ownership
The accessor keeps all array and releaser transfer inside the bridge, so conversion functions never detach an allocator from a live array or attach it to a failed export.

#### Quality and risks

##### Failed conversion cleanup
Import and export failures leave cleanup with the C Data or Arrow C++ object that still owns it, and callers do not invoke a release callback twice.

### Class: RecordBatchAccess

#### Context and goals

##### Responsibility
`arrow_bridge::RecordBatchAccess` provides a borrowed const reference to the C++ batch without exposing mutable ownership.

#### Constraints and strategy

##### Borrowed access
The access function cannot extend the batch or allocator lifetime, so its reference is usable only while the owning wrapper remains alive.

#### Structure

##### Access relationship
The access class is a friend of `RecordBatchWrapper` and remains inside the optional Arrow C++ bridge.

```mermaid
classDiagram
  class RecordBatchWrapper
  class RecordBatchAccess
  class RecordBatch
  RecordBatchWrapper ..> RecordBatchAccess : friend access
  RecordBatchAccess --> RecordBatch : returns borrowed const reference
```

#### Interfaces

##### C++ contract
The accessor returns a non-owning reference for export and other internal bridge use.

```cpp
class RecordBatchAccess {
public:
    [[nodiscard]] static const arrow::RecordBatch& record_batch(
        const RecordBatchWrapper& owner) noexcept;
};
```

#### Behavior

##### Batch borrow
The caller obtains the reference for an operation and finishes using it before destroying or moving the wrapper.

#### Cross-cutting concepts and decisions

##### No retained batch views
Consumers do not keep columns, buffers, or other views of a pool-backed batch beyond the wrapper's lifetime.

#### Quality and risks

##### Borrow lifetime
Using the returned reference after wrapper destruction would access released storage and violates the bridge contract.

## Interfaces

### Arrow C Data boundary
`ArrowArrayWrapper` and `ArrowSchemaPtr` are the core data types shared with worker-facing interfaces; their release ownership follows the [Arrow C Data Interface](https://arrow.apache.org/docs/format/CDataInterface.html).

### Conversion API
Import consumes an `ArrowArrayWrapper` with a caller-provided imported schema, and export consumes a `RecordBatchWrapper` to produce a new C Data wrapper.

```cpp
namespace exasol::udf::v2::arrow_bridge {

arrow::Result<RecordBatchWrapper> import_record_batch(
    interface::ArrowArrayWrapper&& array,
    std::shared_ptr<arrow::Schema> schema);

arrow::Result<interface::ArrowArrayWrapper> export_record_batch(
    RecordBatchWrapper&& batch);

} // namespace exasol::udf::v2::arrow_bridge
```

### Allocator dependency
The bridge carries the project-owned [`MessageBufferReleaser`](allocator_pool.md#buffer-release-ownership) through conversion without exposing the allocator pool or `arrow::MemoryPool` at the core interface boundary.

## Behavior

### Import and export flow
The conversion sequence moves the C array's allocator lifetime into the C++ batch after a successful import and moves it back to the exported C array after a successful export.

```mermaid
sequenceDiagram
  participant Caller
  participant Bridge as Arrow bridge
  participant Arrow as Arrow C++
  Caller->>Bridge: import_record_batch(array, schema)
  Bridge->>Arrow: ImportRecordBatch(array, schema)
  Arrow-->>Bridge: RecordBatch
  Bridge-->>Caller: RecordBatchWrapper(batch, releaser)
  Caller->>Bridge: export_record_batch(batch)
  Bridge->>Arrow: ExportRecordBatch(batch, array)
  Arrow-->>Bridge: success
  Bridge-->>Caller: ArrowArrayWrapper(array, releaser)
```

### Conversion failure
An Arrow error is returned without releasing an allocator before its array or batch, and cleanup follows the live object's release callback rather than assuming a failed operation left its input unchanged.

## Cross-cutting concepts and decisions

### Memory-pool lifetime
The project-owned [`MessageBufferReleaser` contract](allocator_pool.md#buffer-release-ownership) retains non-global allocators, and a null releaser is valid only when the allocator pool guarantees global lifetime.

### Schema lifetime
The caller imports a direction's `ArrowSchemaPtr` once and retains the resulting `std::shared_ptr<arrow::Schema>` for the batches that use it; outgoing C schemas remain separately owned by `ArrowSchemaPtr`.

## Quality and risks

### Import and export errors
Failed import or export returns the original Arrow error and retains release ownership until the still-live C array or C++ batch has completed cleanup.

### Arrow dependency isolation
The API namespace remains independent of Arrow C++ unless a caller explicitly includes and uses the bridge component.
