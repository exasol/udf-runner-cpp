# Runner

## Context and goals

### Purpose
`Runner` composes the accepted-connection path and controls its startup and shutdown so callers can supply workers without owning transport, scheduling, or context construction.

### Scope
This component owns the composition root, its `WorkerFactory`, worker-pool resources, per-connection `Worker`, and `ContextManager`; [connection acceptance](connection_acceptor.md) and [protocol context behavior](context.md) are defined by their component specifications.

## Constraints and strategy

### Composition boundary
The production factory selects concrete internal implementations, while `Runner` validates and composes them through project-owned interfaces so tests can substitute owned fakes without changing worker-facing contracts.

### Resource lifetime
Every accepted connection has one owner at a time, and `Runner` stops and joins all work before releasing the factory, pool, acceptor, or context manager.

## Structure

### Component relationships
`Runner` coordinates the acceptor, reusable worker pool, worker factory, and context manager as shown below; the worker creates a fresh context for each connection.

```mermaid
classDiagram
  class Runner
  class ConnectionAcceptor
  class WorkerPool
  class WorkerFactory
  class Worker
  class ContextManager
  class Context
  Runner *-- ConnectionAcceptor
  Runner *-- WorkerPool
  Runner *-- WorkerFactory
  Runner *-- ContextManager
  WorkerPool o-- Worker
  WorkerFactory ..> Worker : creates callable or object
  Worker --> ContextManager : create(connection)
  ContextManager --> Context : creates
```

### Class: WorkerFactory

#### Context and goals

##### Responsibility
`WorkerFactory` provides the worker callable or object used for an accepted connection.

#### Constraints and strategy

##### Ownership transfer
The caller transfers its `WorkerFactory` to the production factory, which transfers ownership to `Runner` for the duration of all worker activity.

#### Structure

##### Worker creation relationship
`WorkerFactory` supplies worker execution to reusable pool resources without owning connection-scoped protocol state.

```mermaid
classDiagram
  class WorkerFactory
  class WorkerPool
  class Worker
  WorkerPool --> WorkerFactory : obtains worker execution
  WorkerFactory ..> Worker : creates callable or object
```

#### Interfaces

##### Worker creation contract
The factory contract returns a worker callable or object that handles one connection; the exact public declaration is owned by the API interface design.

```cpp
class WorkerFactory {
public:
    virtual ~WorkerFactory() = default;
    virtual WorkerExecution create_worker() = 0;
};
```

#### Behavior

##### Worker resource creation
When a pool resource needs execution, it asks the owned factory for a worker and invokes that worker for one accepted connection.

```mermaid
sequenceDiagram
  participant P as WorkerPool
  participant F as WorkerFactory
  participant W as Worker
  P->>F: create worker execution
  F-->>P: worker callable or object
  P->>W: invoke(connection)
```

#### Cross-cutting concepts and decisions

##### Production selection
The production factory selects a concrete `WorkerFactory`; `Runner` owns its lifetime and does not select or expose its implementation.

#### Quality and risks

##### Factory lifetime
`Runner` keeps the factory alive until every pool resource has stopped and joined, preventing worker creation through a destroyed factory.

### Class: WorkerPool

#### Context and goals

##### Responsibility
`WorkerPool` reuses execution resources to run one `Worker` invocation for each accepted connection.

#### Constraints and strategy

##### Explicit capacity
Pool size, queue limits, and admission policy are runner configuration rather than hidden global state.

#### Structure

##### Worker scheduling relationship
The pool accepts owned connections from `ConnectionAcceptor` and invokes workers obtained from `WorkerFactory`.

```mermaid
classDiagram
  class ConnectionAcceptor
  class WorkerPool
  class WorkerFactory
  ConnectionAcceptor --> WorkerPool : submit(connection)
  WorkerPool --> WorkerFactory : obtain worker
```

#### Interfaces

##### Scheduler-facing contract
`WorkerPool` accepts one owned connection per submission and reports whether it accepted that connection; the [acceptor handoff](connection_acceptor.md#runner-handoff) defines the ownership result.

```cpp
class WorkerPool {
public:
    virtual ~WorkerPool() = default;
    virtual bool submit(Connection connection) = 0;
    virtual void request_stop() noexcept = 0;
    virtual void join() = 0;
};
```

#### Behavior

##### Connection admission
For each submitted connection, the pool either transfers it to a worker resource or rejects it so the submitting acceptor can close it without leaking the descriptor.

```mermaid
flowchart TD
  A[Owned connection submitted] --> B{Pool accepts?}
  B -- yes --> C[Worker resource invokes Worker]
  B -- no --> D[Acceptor reclaims connection]
```

#### Cross-cutting concepts and decisions

##### Resource reuse
Pool resources may be reused after a worker returns, while connection, context, and stream state are created afresh for every invocation.

#### Quality and risks

##### Queue saturation
When capacity is exhausted, the configured admission policy applies and the connection remains accounted for by exactly one owner.

### Class: Worker

#### Context and goals

##### Responsibility
`Worker` adapts one accepted connection into a context-backed protocol session and returns after that session terminates.

#### Constraints and strategy

##### Protocol boundary
`Worker` does not parse wire messages; protocol initialization and close handling remain behind the [Context interface](context_interface.md#worker-facing-interface), while the [Context implementation](context_implementation.md#inbound-dispatch) owns internal stream dispatch.

#### Structure

##### Context creation relationship
Each invocation uses `ContextManager` to create its own connection-scoped context.

```mermaid
classDiagram
  class Worker
  class ContextManager
  class Context
  Worker --> ContextManager : creates context
  Worker --> Context : runs one session
```

#### Interfaces

##### Invocation contract
The worker receives one owned connection and asks the manager for a context whose lifetime ends before the invocation returns.

```cpp
using WorkerExecution = std::function<void(Connection)>;
```

#### Behavior

##### Session execution
The worker creates a context, runs it until normal close, peer disconnect, cancellation, or error, then releases the context and connection resources.

```mermaid
sequenceDiagram
  participant W as Worker
  participant M as ContextManager
  participant C as Context
  W->>M: create(owned connection)
  M-->>W: connection-scoped Context
  W->>C: initialize and run protocol session
  C-->>W: close, disconnect, cancellation, or error
  W->>C: release context
```

#### Cross-cutting concepts and decisions

##### Exception containment
Worker failures remain within the Internal namespace, while cleanup completes before the failure is reported through the runner contract.

#### Quality and risks

##### Invocation isolation
A worker invocation retains no context or descriptor after returning, so later reuse of its pool resource cannot observe prior connection state.

### Class: ContextManager

#### Context and goals

##### Responsibility
`ContextManager` turns an owned connected connection into a context scoped to that connection.

#### Constraints and strategy

##### Construction dependencies
The manager centralizes context construction, protocol dependencies, configured limits, cancellation, and cleanup.

#### Structure

##### Context ownership relationship
The manager creates and transfers a context to the worker; the context then owns the transport and protocol state for that connection.

```mermaid
classDiagram
  class Worker
  class ContextManager
  class Context
  Worker --> ContextManager : create(connection)
  ContextManager ..> Context : constructs
  Worker o-- Context : owns during invocation
```

#### Interfaces

##### Context creation contract
Creation accepts an owned connection and returns either a usable context or an error after reclaiming the connection according to the handoff contract.

```cpp
class ContextManager {
public:
    virtual ~ContextManager() = default;
    virtual Result<std::unique_ptr<Context>> create(Connection connection) = 0;
};
```

#### Behavior

##### Creation failure
If context creation fails, the manager closes or reclaims the connection exactly once and returns the creation error to the worker.

```mermaid
flowchart TD
  A[Owned connection] --> B{Context created?}
  B -- yes --> C[Transfer Context to Worker]
  B -- no --> D[Reclaim connection]
  D --> E[Return creation error]
```

#### Cross-cutting concepts and decisions

##### Endpoint role
The manager configures each context with the runner's server endpoint role; the [Context implementation](context_implementation.md#endpoint-role-configuration) owns the role contract.

#### Quality and risks

##### Publication readiness
The manager publishes a context only after its background I/O dependencies are ready, as defined by the [background I/O component](background_io.md#startup-and-readiness).

## Interfaces

### Component contracts
`Runner` composes the [connection acceptor](connection_acceptor.md#runner-handoff), [worker-facing Context](context_interface.md#worker-facing-interface), and [background I/O](background_io.md#context-facing-interface) through owned Internal interfaces; those component specifications own their respective contracts.

### Composition sketch
The sketch shows ownership at the composition boundary; it is conceptual and does not introduce a new public API or prescribe constructor spelling.

```cpp
struct RunnerComponents {
    std::unique_ptr<WorkerFactory> worker_factory;
    std::unique_ptr<ConnectionAcceptor> acceptor;
    std::unique_ptr<WorkerPool> worker_pool;
    std::unique_ptr<ContextManager> context_manager;
};

class Runner {
public:
    void start();
    void request_shutdown() noexcept;
    void join();
};
```

## Behavior

### Startup and accepted connection
`Runner` validates configuration before starting worker threads, starts the acceptor, and submits each accepted connection to the pool for a fresh worker and context.

```mermaid
sequenceDiagram
  participant U as Runner user
  participant F as Production factory
  participant R as Runner
  participant A as ConnectionAcceptor
  participant P as WorkerPool
  participant W as Worker
  participant M as ContextManager
  U->>F: transfer WorkerFactory and configuration
  F->>R: construct owned components
  R->>R: validate configuration and connect components
  R->>A: start accepting
  A->>P: submit accepted connection
  P->>W: invoke worker(connection)
  W->>M: create(connection)
  M-->>W: Context
```

### Failure cases
| Failure | Required behavior |
| --- | --- |
| Accept failure | Retry transient failures; terminate cleanly for shutdown; surface fatal failures. |
| Queue full | Apply the configured admission policy and keep the accepted connection accounted for without leaking its descriptor. |
| Worker creation failure | Close the connection and report the failure through Runner diagnostics. |
| Context creation failure | Reclaim the connection and return the creation error. |
| Protocol validation error | Let Context perform protocol close handling, then terminate the connection if required. |
| Peer disconnect | Release connection state and return normally unless cleanup fails. |
| Worker exception | Contain it within the Internal namespace and complete descriptor/context cleanup before reporting it. |

### Shutdown
Shutdown stops accepting first, stops new work and requests cancellation, then waits for workers and contexts to finish or reach the configured deadline before releasing owned components in dependency-safe order.

```mermaid
stateDiagram-v2
  [*] --> Configured
  Configured --> Running: validated and started
  Running --> Stopping: shutdown requested
  Stopping --> Joined: acceptor stopped and workers joined
  Joined --> [*]: dependencies destroyed
  Configured --> Failed: invalid configuration or startup failure
  Running --> Failed: fatal accept or worker failure
  Failed --> Joined: cleanup complete
```

## Cross-cutting concepts and decisions

### Dependency direction
Dependencies point from caller-facing API contracts into Internal composition and then into protocol behavior; Internal and third-party implementation types do not leak through the core worker-facing context API.

### Ownership handoff
The connection moves from acceptor to worker to context at successful handoff boundaries, and a failed submission or creation reclaims it exactly once.

## Quality and risks

### Startup and cleanup guarantee
Invalid endpoint configuration is rejected before worker threads start, startup failure leaves no live listener or worker-owned descriptor, and teardown waits for all worker activity before releasing dependencies.

### Concurrent shutdown
Acceptor, queue, pool, and context manager operations remain safe when shutdown races with acceptance, submission, context creation, or peer close; each component owns its detailed thread-safety contract.
