# Thread Factory

## Context and goals

### Purpose
The thread factory gives runner internals a project-owned way to create one execution for one task without depending directly on `std::thread`.

### Scope
This component defines thread creation, start, join, and the standard-library adapter; it does not provide a worker pool, task cancellation, or a general executor.

## Constraints and strategy

### Runtime boundary
`Thread` and `ThreadFactory` live in `exasol::udf::v2::internal`, allowing the composition root to select the runtime while keeping native thread types out of the worker-facing API.

### Monotonic join deadlines
Timed joins use `std::chrono::steady_clock` so a wall-clock adjustment cannot shorten or extend the caller's wait budget.

## Structure

### Component relationships
`ContextManager` receives a `ThreadFactory`, and the selected factory creates a `Thread` that owns one task execution.

```mermaid
classDiagram
  class ContextManager
  class ThreadFactory
  class Thread
  class StandardThreadFactory
  class StandardThread
  class NativeThread
  class StdThreadFacade
  ContextManager --> ThreadFactory : creates per-context thread
  ThreadFactory ..> Thread : create(task)
  StandardThreadFactory ..|> ThreadFactory
  StandardThread ..|> Thread
  StandardThread o-- NativeThread
  NativeThread <|-- StdThreadFacade
  StdThreadFacade o-- StdThreadResource : owns native thread
```

### Class: Thread

#### Context and goals

##### Responsibility
`Thread` represents one task execution with explicit start and join operations.

#### Constraints and strategy

##### Single execution
A thread accepts one task, runs it once after `start()`, and remains joinable until one join succeeds.

#### Structure

##### Thread lifecycle
The lifecycle distinguishes task completion from successful reclamation of the native thread resource.

```mermaid
stateDiagram-v2
  [*] --> Created
  Created --> Running: start()
  Running --> Completed: task returns
  Running --> Created: startup throws
  Completed --> Joined: successful join
  Joined --> Joined: later join
```

#### Interfaces

##### Thread contract
The interface exposes indefinite and deadline-aware joins without exposing a native thread handle.

```cpp
using ThreadTask = std::move_only_function<void()>;

class Thread {
public:
    virtual ~Thread() = default;
    virtual void start() = 0;
    virtual void join() = 0;
    [[nodiscard]] virtual bool join_for(std::chrono::steady_clock::duration timeout) = 0;
    [[nodiscard]] virtual bool join_until(std::chrono::steady_clock::time_point deadline) = 0;
};
```

#### Behavior

##### Start and join ordering
`start()` executes the task exactly once; a successful join waits for task completion and reclaims the native resource, after which all joins complete immediately.

```mermaid
sequenceDiagram
  participant Caller
  participant Thread
  participant Task
  Caller->>Thread: start()
  Thread->>Task: invoke once
  Caller->>Thread: join_until(deadline)
  Task-->>Thread: return
  Thread-->>Caller: joined
```

#### Cross-cutting concepts and decisions

##### Join serialization
Concurrent join callers share one native join transition, while each timed caller waits under its own deadline.

#### Quality and risks

##### Invalid lifecycle calls
Joining before start, joining from the task itself, or starting twice raises `std::logic_error`; destroying a started but unjoined thread violates the lifecycle contract and the native runtime's termination behavior applies.

### Class: ThreadFactory

#### Context and goals

##### Responsibility
`ThreadFactory` creates a `Thread` that owns the supplied task.

#### Constraints and strategy

##### Deferred execution
Factory creation transfers task ownership but does not start execution, allowing the caller to finish component setup first.

#### Structure

##### Factory ownership
The created thread owns its task independently of the factory that created it.

```mermaid
classDiagram
  class ThreadFactory
  class Thread
  class ThreadTask
  ThreadFactory ..> Thread : creates
  Thread o-- ThreadTask : owns
```

#### Interfaces

##### ThreadFactory contract
An empty task is rejected with `std::invalid_argument`; a valid task transfers to the returned `Thread` without starting it.

```cpp
class ThreadFactory {
public:
    virtual ~ThreadFactory() = default;
    [[nodiscard]] virtual std::unique_ptr<Thread> create(ThreadTask task) = 0;
};
```

#### Behavior

##### Create and start
The caller creates a thread, completes dependent initialization, and then calls `start()` when the task's state is ready.

```mermaid
sequenceDiagram
  participant Owner
  participant Factory as ThreadFactory
  participant Thread
  Owner->>Factory: create(task)
  Factory-->>Owner: unstarted Thread
  Owner->>Thread: start()
```

#### Cross-cutting concepts and decisions

##### Factory lifetime
A `Thread` may outlive its factory because the factory transfers the task and does not retain the created execution.

#### Quality and risks

##### Empty task validation
The factory rejects an empty task before creating a native execution resource.

### Class: StandardThread

#### Context and goals

##### Responsibility
`StandardThread` implements the project-owned thread lifecycle over an owning native-thread facade.

#### Constraints and strategy

##### Timed join adaptation
Because `std::thread` has no timed join, `StandardThread` waits for task completion with a condition variable before performing the native join.

#### Structure

##### Completion state
The adapter synchronizes task completion, join ownership, and joined state with a mutex and condition variable.

```mermaid
classDiagram
  class StandardThread
  class NativeThread
  class ThreadTask
  StandardThread o-- NativeThread
  StandardThread o-- ThreadTask
  StandardThread ..> condition_variable : completion wait
```

#### Interfaces

##### StandardThread construction
`StandardThread` receives a task and an owning `NativeThread`; public operations implement the `Thread` contract.

```cpp
class StandardThread final : public Thread {
public:
    StandardThread(ThreadTask task, std::unique_ptr<NativeThread> native_thread);
    void start() override;
    void join() override;
    [[nodiscard]] bool join_for(std::chrono::steady_clock::duration timeout) override;
    [[nodiscard]] bool join_until(std::chrono::steady_clock::time_point deadline) override;
};
```

#### Behavior

##### Completion and native join
The task marks completion and notifies waiters; one caller claims native joining, performs it without holding the completion mutex, then publishes joined state to other callers.

```text
task returns -> lock completion state -> mark completed -> notify all
join_until(deadline) -> wait for completed -> claim native join -> join once -> publish joined -> notify all
```

#### Cross-cutting concepts and decisions

##### Retryable join failure
If native joining throws, `StandardThread` releases its join claim and notifies waiters while retaining completion state so a later caller can retry.

#### Quality and risks

##### Task exceptions
The adapter does not catch exceptions escaping the task, preserving the selected native thread runtime's failure behavior.

### Class: NativeThread

#### Context and goals

##### Responsibility
`NativeThread` isolates native thread operations behind an owned facade used by `StandardThread`.

#### Constraints and strategy

##### Narrow facade
The facade owns and delegates native start, join, and thread identity operations but does not implement timed waits, completion tracking, implicit joins, or detach.

#### Structure

##### Facade ownership
`StandardThread` exclusively owns its `NativeThread` facade, and the facade remains alive until the successful native join completes.

```mermaid
classDiagram
  class StandardThread
  class NativeThread
  StandardThread *-- NativeThread
```

#### Interfaces

##### NativeThread contract
The Internal facade exposes only the native operations needed by `StandardThread`.

```cpp
class NativeThread {
public:
    virtual ~NativeThread() = default;
    virtual void start(ThreadTask task) = 0;
    virtual void join() = 0;
    [[nodiscard]] virtual std::thread::id get_id() const noexcept = 0;
};
```

#### Behavior

##### Native delegation
`StandardThread` delegates startup and the single successful native join through the facade while retaining lifecycle validation and timeout coordination.

```mermaid
sequenceDiagram
  participant S as StandardThread
  participant N as NativeThread
  S->>N: start(task)
  S->>N: join()
```

#### Cross-cutting concepts and decisions

##### Resource lifetime
The facade is destroyed only after the native thread has been successfully joined.

#### Quality and risks

##### Startup failure
A native startup failure leaves no task running; `StandardThread` resets its started state and rethrows the original exception, including `std::system_error`, so startup can be retried.

### Class: StdThreadFacade

#### Context and goals

##### Responsibility
`StdThreadFacade` is the production `NativeThread` implementation that owns one `std::thread`.

#### Constraints and strategy

##### Delegated native operations
The facade provides the standard-library operations required by `NativeThread` and leaves lifecycle coordination to `StandardThread`.

#### Structure

##### Native thread ownership
`StdThreadFacade` exclusively owns the standard thread resource and releases it only through the delegated join operation.

```mermaid
classDiagram
  class NativeThread
  class StdThreadFacade
  class StdThreadResource
  StdThreadFacade ..|> NativeThread
  StdThreadFacade *-- StdThreadResource : owns native thread
```

#### Interfaces

##### Standard-library adapter
The adapter exposes start with task ownership, join, and native thread identity through the Internal facade.

```cpp
class StdThreadFacade final : public NativeThread {
public:
    void start(ThreadTask task) override;
    void join() override;
    [[nodiscard]] std::thread::id get_id() const noexcept override;
};
```

#### Behavior

##### Start and join delegation
`StdThreadFacade` starts its owned `std::thread` with the task and joins that same native resource when `StandardThread` claims the successful join transition.

```mermaid
sequenceDiagram
  participant S as StandardThread
  participant F as StdThreadFacade
  participant T as std::thread
  S->>F: start(task)
  F->>T: launch task
  S->>F: join()
  F->>T: join()
```

#### Cross-cutting concepts and decisions

##### No implicit cleanup
The facade neither detaches nor silently joins a running task when destroyed.

#### Quality and risks

##### Resource lifetime
`StandardThread` successfully joins before destroying the facade, so the native thread cannot outlive its owner.

### Class: StandardThreadFactory

#### Context and goals

##### Responsibility
`StandardThreadFactory` creates `StandardThread` instances backed by fresh native-thread facades.

#### Constraints and strategy

##### Injectable native creation
An optional move-only creator lets tests inject an owning facade that delegates to real standard threads while controlling one-shot native failures and join timing.

#### Structure

##### Factory construction path
The default factory selects `StdThreadFacade`; the injected factory uses the supplied creator for each valid task.

```mermaid
classDiagram
  class StandardThreadFactory
  class StdThreadFacade
  class StandardThread
  StandardThreadFactory ..> StdThreadFacade : default creator
  StandardThreadFactory ..> StandardThread : creates
```

#### Interfaces

##### StandardThreadFactory contract
The production factory implements `ThreadFactory`; an empty injected creator is invalid, and a creator returning null raises `std::logic_error`.

```cpp
using NativeThreadCreator = std::move_only_function<std::unique_ptr<NativeThread>()>;

class StandardThreadFactory final : public ThreadFactory {
public:
    StandardThreadFactory();
    explicit StandardThreadFactory(NativeThreadCreator creator);
    [[nodiscard]] std::unique_ptr<Thread> create(ThreadTask task) override;
};
```

#### Behavior

##### Per-task creation
Each successful call creates a fresh facade and a thread that exclusively owns the facade and task, so the resulting thread can outlive the factory and creator.

```mermaid
sequenceDiagram
  participant Caller
  participant Factory as StandardThreadFactory
  participant Creator as NativeThreadCreator
  participant Thread as StandardThread
  Caller->>Factory: create(task)
  Factory->>Creator: create native facade
  Creator-->>Factory: owning facade
  Factory-->>Caller: StandardThread(task, facade)
```

#### Cross-cutting concepts and decisions

##### Failure injection
The creator seam makes startup, native join failure recovery, and a competing caller's timeout deterministic without exhausting system resources or relying on sleeps.

#### Quality and risks

##### Runtime exception behavior
Empty tasks are rejected before the injected creator runs; native creation failures preserve their original exception, while invalid creator configuration and null results use explicit standard exceptions.

## Interfaces

### ContextManager dependency
`ContextManager` depends on the [ThreadFactory contract](#threadfactory-contract), and the [Background I/O component](background_io.md#context-facing-interface) owns the returned thread's task lifecycle.

### Context integration
The selected factory creates each context's background I/O thread; context shutdown requests completion and successfully joins the thread before releasing state used by its task.

## Behavior

### One task lifecycle
The factory creates an unstarted thread, the owner starts the task after setup, and the owner joins successfully before releasing task state.

```mermaid
sequenceDiagram
  participant Owner
  participant Factory as ThreadFactory
  participant Thread
  participant Task
  Owner->>Factory: create(task)
  Factory-->>Owner: unstarted Thread
  Owner->>Thread: start()
  Thread->>Task: invoke once
  Owner->>Thread: join_until(deadline)
  Task-->>Thread: return
  Thread-->>Owner: joined
```

### Timed join semantics
`join_for(timeout)` converts its relative duration to one steady-clock deadline at entry and follows `join_until(deadline)`, while each internal wait rechecks that monotonic deadline so nested work cannot reset the caller's time budget.

### Timeout and retry
A zero timeout or expired deadline performs no wait and succeeds only when the complete join can finish immediately; a timed-out join leaves the task running and joinable, and a later join can succeed.

### Boundary values
Negative `join_for()` durations raise `std::invalid_argument`, while an extremely large duration whose deadline would overflow is treated as `steady_clock::time_point::max()`.

### Timeout accuracy
Timed joins return after observing their deadline subject to scheduler and clock granularity; operating-system scheduling may delay the caller beyond the requested deadline.

## Cross-cutting concepts and decisions

### Join ownership
Exactly one caller performs native joining, and competing join callers wait for that transition using their own timeout or deadline.

### Runtime exception boundary
Task exceptions retain the selected native runtime's behavior; transporting task failures to other runner components is outside this abstraction.

## Quality and risks

### Deterministic lifecycle coverage
The injected facade supports deterministic checks for task gates, concurrent joiners, native startup and join failures, timeout handling, move-only tasks, repeated joins, and invalid lifecycle calls.

### Destruction contract
A started thread is joined before destruction; the abstraction never silently blocks in its destructor or detaches work.

### Build assumption
The v2 module uses C++23, which provides `std::move_only_function` for the move-only task contract.
