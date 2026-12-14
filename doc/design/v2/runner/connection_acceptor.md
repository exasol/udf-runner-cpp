# ConnectionAcceptor

## Context and goals

### Purpose
`ConnectionAcceptor` waits for incoming transport connections and returns each accepted connection to `Runner` as an owned `Connection` object.

### Scope
This component owns transport acceptance and shutdown wakeup; [Runner's ownership handoff](runner.md#ownership-handoff) defines scheduling, and [SocketListener's accept handoff](socket.md#accept-handoff) defines the accepted-socket contract.

## Constraints and strategy

### Transport-neutral boundary
The acceptance contract exposes a polymorphic `Connection` and `ConnectionType` without exposing Unix-domain address types, raw descriptors, or a specific listener implementation.

### Initial transport
The first production implementation accepts Unix-domain stream sockets and labels each returned connection `ConnectionType::UnixDomainSocket`; `ConnectionType::Tcp` reserves the transport variant without defining a TCP implementation.

## Structure

### Component relationships
`ConnectionAcceptor` returns one owned connection per successful accept operation, and `Runner` submits that connection to its worker scheduler.

```mermaid
classDiagram
  class Runner
  class ConnectionAcceptor
  class Connection
  class CallerThreadSocketConnectionAcceptor
  class SocketListener
  class SocketConnection
  class Socket
  Runner --> ConnectionAcceptor : get_next_connection()
  ConnectionAcceptor ..> Connection : returns
  CallerThreadSocketConnectionAcceptor ..|> ConnectionAcceptor
  CallerThreadSocketConnectionAcceptor --> SocketListener : owns
  CallerThreadSocketConnectionAcceptor ..> SocketConnection : constructs
  SocketConnection --> Socket : owns until take_socket()
```

### Class: ConnectionAcceptor

#### Context and goals

##### Responsibility
`ConnectionAcceptor` supplies accepted connections and provides a shutdown operation that wakes an outstanding accept wait.

#### Constraints and strategy

##### Polymorphic connection results
The acceptor returns `std::unique_ptr<Connection>` so transport-specific connection objects have one explicit owner while sharing one runner-facing contract.

#### Structure

##### Interface relationship
`Runner` owns a `ConnectionAcceptor` and invokes it synchronously from the caller thread.

```mermaid
classDiagram
  class Runner
  class ConnectionAcceptor {
    +get_next_connection(timeout) unique_ptr~Connection~
    +shutdown() void
  }
  Runner --> ConnectionAcceptor
```

#### Interfaces

##### C++ contract
The optional timeout uses a monotonic duration; `nullptr` represents timeout or completed shutdown, while listener failures throw `std::system_error`.

```cpp
enum class ConnectionType { UnixDomainSocket, Tcp };
using ConnectionTimeout = std::optional<std::chrono::steady_clock::duration>;

class Connection {
public:
    virtual ~Connection() = default;
    [[nodiscard]] virtual ConnectionType get_type() const noexcept = 0;
};

class ConnectionAcceptor {
public:
    virtual ~ConnectionAcceptor() = default;
    [[nodiscard]] virtual std::unique_ptr<Connection>
    get_next_connection(ConnectionTimeout timeout) = 0;
    virtual void shutdown() = 0;
};
```

#### Behavior

##### Accept result
Each call returns one accepted connection, returns `nullptr` when its timeout expires or shutdown has begun, and reports a listener failure with `std::system_error`.

```mermaid
sequenceDiagram
  participant R as Runner
  participant A as ConnectionAcceptor
  participant L as SocketListener
  R->>A: get_next_connection(timeout)
  A->>L: wait for readiness
  L-->>A: accepted socket
  A-->>R: unique_ptr<Connection>
```

#### Cross-cutting concepts and decisions

##### Synchronous acceptance
The initial contract performs acceptance on the caller thread and serializes concurrent `get_next_connection()` calls so only one listener wait and accept operation runs at a time.

#### Quality and risks

##### Bounded wait
An absent timeout permits an indefinite wait, while a finite timeout bounds the listener wait unless a fatal listener error occurs first.

### Class: Connection

#### Context and goals

##### Responsibility
`Connection` represents one transport connection accepted by an acceptor and carries the transport type used by context creation.

#### Constraints and strategy

##### Transport classification
The base class exposes only `ConnectionType`, leaving transport-specific state and operations in concrete subclasses.

#### Structure

##### Concrete connection relationship
`SocketConnection` is the initial concrete connection and owns one `socket::Socket`.

```mermaid
classDiagram
  class Connection {
    <<interface>>
    +get_type() ConnectionType
  }
  class SocketConnection
  SocketConnection ..|> Connection
```

#### Interfaces

##### C++ contract
The connection type is immutable metadata exposed through a virtual, non-throwing accessor.

```cpp
class Connection {
public:
    virtual ~Connection() = default;
    [[nodiscard]] virtual ConnectionType get_type() const noexcept = 0;
};
```

#### Behavior

##### Context selection
The worker passes the owned connection to `ContextManager`, which selects the corresponding context-creation path from its type.

```text
connection = acceptor.get_next_connection(timeout)
if connection is not null:
    runner.submit(connection)
```

#### Cross-cutting concepts and decisions

##### Single-owner transfer
The `unique_ptr` returned from acceptance transfers the connection owner to `Runner`, then to the worker, and finally to `ContextManager` without duplicating transport ownership.

#### Quality and risks

##### Unsupported transport
Context creation reports an error for a connection type without a configured implementation and reclaims that connection through normal unique ownership.

### Class: SocketConnection

#### Context and goals

##### Responsibility
`SocketConnection` wraps an accepted socket and identifies it as a socket-backed connection.

#### Constraints and strategy

##### Socket ownership
The object owns a `std::unique_ptr<socket::Socket>` until `take_socket()` transfers that owner to context creation.

#### Structure

##### Owned socket relationship
`SocketConnection` contains exactly one owning socket handle and does not expose a raw-descriptor handoff.

```mermaid
classDiagram
  class SocketConnection {
    -unique_ptr~Socket~ socket
    +get_type() ConnectionType
    +take_socket() unique_ptr~Socket~
  }
  class Socket
  SocketConnection --> Socket : owns
```

#### Interfaces

##### C++ contract
The concrete connection returns its fixed type and provides a one-time ownership transfer to its consumer.

```cpp
class SocketConnection final : public Connection {
public:
    explicit SocketConnection(std::unique_ptr<socket::Socket> socket,
                              ConnectionType type);
    [[nodiscard]] ConnectionType get_type() const noexcept override;
    [[nodiscard]] std::unique_ptr<socket::Socket> take_socket() noexcept;
};
```

#### Behavior

##### Socket handoff
On successful context creation, `take_socket()` moves the socket to the new context and leaves `SocketConnection` without socket ownership.

```mermaid
sequenceDiagram
  participant W as Worker
  participant C as SocketConnection
  participant M as ContextManager
  W->>M: create(connection)
  M->>C: take_socket()
  C-->>M: unique_ptr<Socket>
```

#### Cross-cutting concepts and decisions

##### No descriptor duplication
Socket ownership passes through the connection object rather than a raw file descriptor or a second socket factory.

#### Quality and risks

##### Failed context creation
If context creation fails before the transfer, destroying the connection closes its owned socket; after transfer, the context manager or new context owns cleanup.

### Class: SocketListener

#### Context and goals

##### Responsibility
`SocketListener` provides the socket-specific operations used by the caller-thread acceptor.

#### Constraints and strategy

##### Borrowed listener descriptor
The listener retains ownership of its native descriptor; `native_handle()` lends the descriptor to epoll registration and `accept_socket()` returns ownership of each accepted socket.

#### Structure

##### Acceptor relationship
`CallerThreadSocketConnectionAcceptor` owns a `SocketListener` and uses its native handle only for readiness registration.

```mermaid
classDiagram
  class SocketListener {
    <<interface>>
    +native_handle() int
    +accept_socket() unique_ptr~Socket~
  }
  CallerThreadSocketConnectionAcceptor --> SocketListener : owns
```

#### Interfaces

##### C++ contract
The listener surface exposes the borrowed descriptor and returns an owned socket for each successful accept.

```cpp
class SocketListener {
public:
    virtual ~SocketListener() = default;
    [[nodiscard]] virtual int native_handle() const noexcept = 0;
    [[nodiscard]] virtual std::unique_ptr<socket::Socket> accept_socket() = 0;
};
```

#### Behavior

##### Ready listener
When epoll reports the listener descriptor readable, the acceptor calls `accept_socket()` and wraps the resulting socket in a `SocketConnection`.

#### Cross-cutting concepts and decisions

##### Socket library boundary
The listener consumes the socket interface defined by [Socket's ownership and acceptance contract](socket.md#listener-to-connection-handoff), keeping acceptor logic independent of native socket calls.

#### Quality and risks

##### Listener error
An accept failure propagates from `accept_socket()` as `std::system_error` and is not converted into a timeout result.

### Class: CallerThreadSocketConnectionAcceptor

#### Context and goals

##### Responsibility
`CallerThreadSocketConnectionAcceptor` implements `ConnectionAcceptor` by waiting for listener or shutdown readiness on the caller thread.

#### Constraints and strategy

##### Readiness and wakeup
The acceptor owns the listener, epoll instance, and shutdown `EventFd`; it registers the listener's borrowed descriptor and eventfd during construction.

#### Structure

##### Readiness resources
The epoll instance observes the listener and eventfd, while the listener remains the sole owner of its listening descriptor.

```mermaid
classDiagram
  class CallerThreadSocketConnectionAcceptor {
    -unique_ptr~SocketListener~ listener
    -unique_ptr~LinuxEpoll~ epoll
    -unique_ptr~EventFd~ shutdown_event
    +get_next_connection(timeout)
    +shutdown()
  }
  CallerThreadSocketConnectionAcceptor --> SocketListener : owns
  CallerThreadSocketConnectionAcceptor --> LinuxEpoll : owns
  CallerThreadSocketConnectionAcceptor --> EventFd : owns
```

#### Interfaces

##### C++ construction contract
Construction supplies the transport type and the owned socket listener and readiness resources; production currently selects `ConnectionType::UnixDomainSocket`.

```cpp
class CallerThreadSocketConnectionAcceptor final : public ConnectionAcceptor {
public:
    CallerThreadSocketConnectionAcceptor(
        std::unique_ptr<SocketListener> listener,
        std::unique_ptr<LinuxEpoll> epoll,
        std::unique_ptr<EventFd> shutdown_event,
        ConnectionType connection_type);
    [[nodiscard]] std::unique_ptr<Connection>
    get_next_connection(ConnectionTimeout timeout) override;
    void shutdown() override;
};
```

#### Behavior

##### Wait, accept, and shutdown
The acceptor waits for at most the requested timeout, returns `nullptr` on timeout or shutdown, prioritizes a shutdown event if listener readiness arrives at the same time, and wraps a ready listener's accepted socket with the configured connection type.

```mermaid
sequenceDiagram
  participant R as Runner
  participant A as CallerThreadSocketConnectionAcceptor
  participant E as LinuxEpoll
  participant L as SocketListener
  R->>A: get_next_connection(timeout)
  A->>E: wait(listener, shutdown_event, timeout)
  alt shutdown ready
    E-->>A: shutdown event
    A-->>R: nullptr
  else listener ready
    E-->>A: listener event
    A->>L: accept_socket()
    L-->>A: Socket
    A-->>R: SocketConnection
  else timeout
    E-->>A: timeout
    A-->>R: nullptr
  end
```

#### Cross-cutting concepts and decisions

##### Shutdown ownership
`shutdown()` sets the shutdown state under a mutex and signals the eventfd; it wakes blocked callers but does not close or destroy the listener, which remains owned until callers stop using the acceptor and its destructor runs.

#### Quality and risks

##### Concurrent operations
Concurrent `get_next_connection()` calls are serialized, and after shutdown all subsequent calls return `nullptr` without waiting.

## Interfaces

### Runner handoff
`Runner` obtains accepted values through its [ownership handoff](runner.md#ownership-handoff) and owns each returned `Connection` until it submits that connection to the worker scheduler.

### Socket contract
The socket-backed implementation uses the [Socket interface](socket.md#accept-handoff) after `SocketConnection::take_socket()` transfers ownership to `ContextManager`.

### Readiness contract
The caller-thread implementation uses [Linux epoll registration ownership](epoll.md#registration-ownership) and the eventfd wakeup without transferring listener-descriptor ownership.

## Behavior

### Accept and hand off
For each listener readiness event, the acceptor accepts one socket and returns it as a transport-tagged connection; `Runner` owns the connection returned from that call and applies its scheduling policy.

```mermaid
sequenceDiagram
  participant A as ConnectionAcceptor
  participant R as Runner
  participant P as WorkerPool
  participant W as Worker
  participant M as ContextManager
  A-->>R: unique_ptr<Connection>
  R->>P: submit(connection)
  P->>W: invoke(connection)
  W->>M: create(connection)
```

## Cross-cutting concepts and decisions

### Shutdown semantics
Shutdown is a wakeup and state transition rather than immediate listener destruction, allowing the waiting caller to leave epoll before resource teardown.

## Quality and risks

### Descriptor and connection ownership
The listener owns its listening descriptor, the acceptor owns accepted connections until it returns them, and each transfer uses a unique owner so timeout, shutdown, enqueue failure, or context creation failure cannot silently duplicate ownership.
