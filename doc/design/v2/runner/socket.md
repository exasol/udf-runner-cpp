# Socket

## Context and goals

### Purpose
The socket component provides move-only RAII ownership for connected stream sockets and listeners while exposing partial-progress byte I/O and borrowed readiness descriptors to runner components.

### Scope
The component owns descriptor lifetime and the Unix-domain transport implementation; [ConnectionAcceptor's acceptance and handoff behavior](connection_acceptor.md#accept-and-hand-off) is defined by its component contract, while framing, timeouts, and protocol handling remain above the socket boundary.

## Constraints and strategy

### Transport-neutral stream contract
`Socket` uses byte spans and partial-progress operations so consumers depend on a stream contract that can support other transports without exposing POSIX `iovec` or transport-specific addresses.

### Initial platform and transport
The production implementation is Linux/POSIX-specific and provides filesystem-path Unix-domain stream sockets; TCP, TLS, datagrams, name resolution, and transport-specific socket options remain outside this component.

## Structure

### Socket component relationships
`OwnedFileDescriptor` owns native descriptors, `UnixSocket` implements the stream interface, and `UnixSocketListener` implements `SocketListener` and returns connected sockets.

```mermaid
classDiagram
  class OwnedFileDescriptor
  class Socket {
    <<abstract>>
  }
  class SocketListener {
    <<abstract>>
  }
  class UnixSocket
  class UnixSocketListener
  UnixSocket --|> Socket
  UnixSocketListener --|> SocketListener
  UnixSocketListener ..> UnixSocket : accepts
  UnixSocket *-- OwnedFileDescriptor
  UnixSocketListener *-- OwnedFileDescriptor
```

### Class: OwnedFileDescriptor

#### Context and goals

##### Responsibility
`OwnedFileDescriptor` is the move-only RAII value that owns one native descriptor and the POSIX facade used to close it.

#### Constraints and strategy

##### Ownership transfer
The descriptor is adopted once, moved explicitly, or released as a raw handle; copying is disabled so two objects cannot close the same descriptor.

#### Structure

##### Descriptor state
The object contains either a valid owned descriptor or `-1`, together with the shared POSIX facade needed for cleanup.

```mermaid
classDiagram
  class OwnedFileDescriptor
  class Posix
  OwnedFileDescriptor --> Posix : uses to close
```

#### Interfaces

##### C++ contract
The public operations express adoption, move ownership, idempotent close, and release.

```cpp
class OwnedFileDescriptor {
public:
    static OwnedFileDescriptor adopt_native_handle(int fd, std::shared_ptr<posix::Posix> posix);
    ~OwnedFileDescriptor() noexcept;
    OwnedFileDescriptor(const OwnedFileDescriptor&) = delete;
    OwnedFileDescriptor& operator=(const OwnedFileDescriptor&) = delete;
    OwnedFileDescriptor(OwnedFileDescriptor&&) noexcept;
    OwnedFileDescriptor& operator=(OwnedFileDescriptor&&) noexcept;
    int native_handle() const noexcept;
    bool is_open() const noexcept;
    void close() noexcept;
    int release_native_handle() noexcept;
};
```

#### Behavior

##### Adopt and release
Adoption makes the wrapper responsible for closing the descriptor; `release_native_handle()` returns the raw descriptor and leaves the wrapper empty, while `close()` and destruction close an owned descriptor at most once.

#### Cross-cutting concepts and decisions

##### POSIX facade lifetime
The descriptor wrapper retains its POSIX facade so descriptor cleanup remains available after the object that created the wrapper has gone away.

#### Quality and risks

##### Invalid adoption
Adopting an invalid descriptor is rejected, and callers must not use or close the raw descriptor after successful adoption.

### Class: Socket

#### Context and goals

##### Responsibility
`Socket` is the common non-copyable interface for an owned connected byte stream, including descriptor access, shutdown, close, release, and partial-progress reads and writes.

#### Constraints and strategy

##### Caller-owned buffers
Read and write operations receive non-owning spans that remain valid until the operation returns; the returned byte count tells the caller how far to advance without mutating its spans.

#### Structure

##### Stream interface relationships
The base class defines the operations implemented by each concrete stream transport, and `UnixSocket` is the initial implementation.

```mermaid
classDiagram
  class Socket {
    <<abstract>>
    +native_handle() int
    +is_open() bool
    +close() void
    +release_native_handle() OwnedFileDescriptor
    +shutdown(Shutdown) void
    +read_some(buffers) size_t
    +write_some(buffers) size_t
  }
  class UnixSocket
  UnixSocket --|> Socket
```

#### Interfaces

##### C++ contract
The base class keeps vector I/O independent of POSIX buffer structures and provides single-buffer convenience overloads.

```cpp
enum class Shutdown { Receive, Send, Both };

class Socket {
public:
    virtual ~Socket() = default;
    virtual int native_handle() const noexcept = 0; // borrowed
    virtual bool is_open() const noexcept = 0;
    virtual void close() noexcept = 0;
    virtual OwnedFileDescriptor release_native_handle() noexcept = 0;
    virtual void shutdown(Shutdown how) = 0;
    virtual std::size_t read_some(std::span<const std::span<std::byte>> buffers) = 0;
    virtual std::size_t write_some(std::span<const std::span<const std::byte>> buffers) = 0;
    std::size_t read_some(std::span<std::byte> buffer);
    std::size_t write_some(std::span<const std::byte> buffer);
};
```

#### Behavior

##### Partial-progress I/O
A non-empty operation performs at most one successful kernel transfer after retrying `EINTR`, returns its byte count even when progress is partial, reports `EAGAIN`/`EWOULDBLOCK` as `std::system_error`, and returns zero for read EOF or empty supplied buffers.

#### Cross-cutting concepts and decisions

##### Borrowed readiness handle
`native_handle()` returns a borrowed descriptor that consumers may register for readiness but must not close or retain after the socket's lifetime or ownership changes.

#### Quality and risks

##### Descriptor and error contract
Closed-socket and syscall failures throw `std::system_error` using `std::generic_category()`; `close()` is idempotent and `noexcept`, so close failures are not reported or retried.

### Class: SocketListener

#### Context and goals

##### Responsibility
`SocketListener` provides the transport-neutral acceptance boundary used by the runner to observe readiness and accept a connected `Socket`.

#### Constraints and strategy

##### Readiness ownership
The listener exposes a borrowed readiness descriptor but leaves waiting and scheduling to its caller.

#### Structure

##### Listener interface
`UnixSocketListener` implements this interface while retaining the concrete `accept()` operation for callers that require `UnixSocket`.

```mermaid
classDiagram
  class SocketListener {
    <<abstract>>
    +native_handle() int
    +accept_socket() unique_ptr~Socket~
  }
  class UnixSocketListener
  UnixSocketListener --|> SocketListener
```

#### Interfaces

##### C++ contract
The interface returns a uniquely owned abstract stream socket after one accepted connection.

```cpp
class SocketListener {
public:
    virtual ~SocketListener() = default;
    virtual int native_handle() const noexcept = 0; // borrowed
    virtual std::unique_ptr<Socket> accept_socket() = 0;
};
```

#### Behavior

##### Accept handoff
After readiness indicates a pending connection, `accept_socket()` accepts one connection and transfers it to the caller as `std::unique_ptr<Socket>`.

#### Cross-cutting concepts and decisions

##### Listener ownership boundary
The listener owns its listening descriptor and does not transfer it as part of accepting a connection.

#### Quality and risks

##### Listener lifecycle
The borrowed listener descriptor remains valid only while the listener remains open and unmoved.

### Class: UnixSocket

#### Context and goals

##### Responsibility
`UnixSocket` owns one connected Unix-domain stream descriptor and implements the `Socket` contract.

#### Constraints and strategy

##### Explicit construction
The socket is created by connecting to a filesystem path or by adopting an owned descriptor verified to be a Unix-domain stream socket.

#### Structure

##### Descriptor ownership
`UnixSocket` contains one `OwnedFileDescriptor` and exposes only borrowed descriptor observation or explicit ownership release.

```mermaid
classDiagram
  UnixSocket --|> Socket
  UnixSocket *-- OwnedFileDescriptor
```

#### Interfaces

##### C++ contract
The concrete API provides Unix path connection and descriptor adoption while overriding the stream operations.

```cpp
class UnixSocket final : public Socket {
public:
    static UnixSocket connect(const std::filesystem::path& path,
                              const std::shared_ptr<posix::Posix>& posix);
    static UnixSocket adopt_native_handle(OwnedFileDescriptor owned_fd);
    // Socket overrides; move-only.
};
```

#### Behavior

##### Connect and transfer data
`connect()` creates a close-on-exec Unix stream socket and connects it to the path; reads and writes use vectored operations, retry `EINTR`, and preserve partial progress in their return values.

#### Cross-cutting concepts and decisions

##### Blocking mode
The socket library preserves the descriptor's blocking mode; callers select nonblocking behavior and use the borrowed handle with their readiness mechanism.

#### Quality and risks

##### Adoption validation
Adoption rejects an empty descriptor or one that is not an `AF_UNIX` `SOCK_STREAM` socket, and retains descriptor ownership if validation throws.

### Class: UnixSocketListener

#### Context and goals

##### Responsibility
`UnixSocketListener` owns a filesystem-path Unix-domain listening socket and implements transport-neutral and Unix-specific acceptance.

#### Constraints and strategy

##### Path safety
Binding rejects empty or overlong paths and does not unlink an existing path before binding, so an address-in-use error cannot remove another process's socket.

#### Structure

##### Listener resources
The listener owns its descriptor, bound path, and POSIX facade; accepted connections become independent `UnixSocket` owners.

```mermaid
classDiagram
  UnixSocketListener --|> SocketListener
  UnixSocketListener *-- OwnedFileDescriptor
  UnixSocketListener ..> UnixSocket : accept()
```

#### Interfaces

##### C++ contract
`bind()` creates the listener, `accept()` preserves the concrete Unix type, and `accept_socket()` exposes the transport-neutral type.

```cpp
class UnixSocketListener final : public SocketListener {
public:
    static UnixSocketListener bind(const std::filesystem::path& path,
                                   std::shared_ptr<posix::Posix> posix,
                                   int backlog = SOMAXCONN);
    UnixSocket accept(int flags = SOCK_CLOEXEC) const;
    std::unique_ptr<Socket> accept_socket() override;
    // close(), release_native_handle(), and borrowed native_handle().
};
```

#### Behavior

##### Bind, accept, and cleanup
`bind()` creates a close-on-exec listener; if `listen()` fails after a successful bind, the new path is removed, and after successful binding close, destruction, or descriptor release also removes the bound path.

#### Cross-cutting concepts and decisions

##### Accepted descriptor flags
`accept()` defaults to `SOCK_CLOEXEC` and accepts caller-selected `SOCK_NONBLOCK` and `SOCK_CLOEXEC` flags without changing listener mode.

#### Quality and risks

##### Nonblocking acceptance
When the listener is nonblocking and no connection is pending, acceptance reports the would-block condition as `std::system_error` rather than returning an empty socket.

## Interfaces

### Runner-facing socket contracts
The runner consumes a `Socket` for byte transport and a `SocketListener` for readiness-driven acceptance; the [ConnectionAcceptor contract](connection_acceptor.md#accept-and-hand-off) defines how accepted sockets enter worker scheduling.

### Transport compatibility
Future stream transports implement the same span-based `Socket` contract, while transport-specific endpoints, handshakes, and settings remain in their own component interfaces.

A future `TcpSocket` implements the common stream operations and adds TCP-specific endpoint and connect/listen types without changing `Socket`; settings such as keepalive and `TCP_NODELAY` remain outside the common interface. A future `TlsSocket` owns a `std::unique_ptr<Socket>` for its underlying transport and exposes that transport's descriptor only as a borrowed readiness handle. TLS handshaking, certificates, and encrypted I/O remain TLS-specific. It still honors the common buffer-list read and write operations, even if its TLS engine processes one segment at a time or uses temporary contiguous storage.

## Behavior

### Listener-to-connection handoff
The listener accepts exactly one connection per call, transfers its ownership as a socket object, and leaves protocol framing and connection processing to the caller.

```mermaid
sequenceDiagram
  participant R as Readiness scheduler
  participant L as SocketListener
  participant S as Socket
  R->>L: wait for native_handle readiness
  R->>L: accept_socket()
  L-->>R: unique_ptr<Socket>
```

### Partial-progress stream transfer
The caller owns the buffers, advances them by the returned byte count, and retries according to its own timeout, cancellation, and readiness policy.

```text
remaining = buffers
while data remains:
    transferred = socket.read_some(remaining) // or write_some(remaining)
    advance remaining by transferred bytes
```

## Cross-cutting concepts and decisions

### Move-only RAII ownership
Concrete sockets, listeners, and descriptor wrappers transfer ownership explicitly through move operations, `release_native_handle()`, or accepted connection return values.

### Separation from protocol policy
The socket layer performs byte I/O and descriptor lifecycle only; framing, timeouts, polling loops, cancellation, and protocol close behavior belong to higher layers.

### Legacy socket lessons
The legacy socket code used raw Unix listener descriptors, copied descriptors without explicit ownership, and mutated `iovec` entries while completing whole transfers. Its TLS wrappers could not provide vectored direct reads and writes. The move-only descriptor owner, partial-progress buffer contract, and transport-neutral buffer-list operations address these constraints.

## Quality and risks

### Thread safety
One socket or listener object does not support concurrent close, move, release, or I/O; callers serialize lifecycle operations and define their own read/write concurrency policy.

### Vectored I/O limits
The implementation validates `IOV_MAX` and total transfer size, retries `EINTR`, and reports other syscall failures without interpreting them as EOF or successful zero-byte progress.
