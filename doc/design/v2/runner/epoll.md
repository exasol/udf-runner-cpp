# Linux epoll

## Context and goals

### Purpose
`LinuxEpoll` waits for readiness on registered descriptors and reports each event with its caller-provided token.

### Scope
This component defines the epoll abstraction and registration lifetime; the [background I/O design](background_io.md#descriptor-readiness) defines how the runner scheduler consumes readiness events.

## Constraints and strategy

### Linux boundary
The abstraction is specific to v2/Linux, while production system calls pass through the injectable `posix::Posix` interface.

### Readiness model
The initial contract uses level-triggered readable and writable interest, with writable interest enabled only while the consumer has pending output.

## Structure

### Component relationships
`LinuxEpoll` owns the readiness-wait capability, while each `EpollRegistration` owns one registration for a borrowed descriptor.

```mermaid
classDiagram
  class LinuxEpoll
  class NativeLinuxEpoll
  class EpollRegistration
  class NativeEpollRegistration
  class Posix
  class EventLoopInterface
  LinuxEpoll <|.. NativeLinuxEpoll
  EpollRegistration <|.. NativeEpollRegistration
  NativeLinuxEpoll --> Posix : system calls
  NativeLinuxEpoll o-- EpollRegistration : creates
  EventLoopInterface ..> LinuxEpoll : scheduler waits
```

### Class: LinuxEpoll

#### Context and goals

##### Responsibility
`LinuxEpoll` provides descriptor registration and readiness waiting without exposing native epoll event structures.

#### Constraints and strategy

##### Injectable contract
Consumers and tests depend on an abstract interface so readiness handling can be exercised without native descriptors.

#### Structure

##### Registration relationship
`LinuxEpoll` creates a registration object for each borrowed descriptor and does not expose separate modify or remove operations.

```mermaid
classDiagram
  class LinuxEpoll
  class EpollRegistration
  LinuxEpoll ..> EpollRegistration : add()
```

#### Interfaces

##### C++ contract
The caller supplies event capacity through the initial vector size, and `wait()` replaces the vector contents with the delivered events.

```cpp
struct EpollInterest {
    bool readable = false;
    bool writable = false;
};

struct EpollReadyEvent {
    std::uint64_t token = 0;
    bool readable = false;
    bool writable = false;
    bool error = false;
    bool hangup = false;
    bool peer_closed = false;
};

class LinuxEpoll {
public:
    virtual ~LinuxEpoll() = default;
    LinuxEpoll(const LinuxEpoll&) = delete;
    LinuxEpoll& operator=(const LinuxEpoll&) = delete;
    LinuxEpoll(LinuxEpoll&&) = delete;
    LinuxEpoll& operator=(LinuxEpoll&&) = delete;

    virtual std::unique_ptr<EpollRegistration> add(
        int file_descriptor, EpollInterest interest, std::uint64_t token) = 0;
    virtual void wait(
        std::vector<EpollReadyEvent>& events,
        std::optional<std::chrono::milliseconds> timeout) = 0;

protected:
    LinuxEpoll() = default;
};
```

#### Behavior

##### Readiness wait
`wait()` returns exactly the readiness events delivered before the optional timeout, translating native event flags into `EpollReadyEvent` values.

#### Cross-cutting concepts and decisions

##### Ready-event identity
The caller-provided token is the sole identity carried from registration to the delivered readiness event.

#### Quality and risks

##### Timeout preservation
An interrupted finite wait retries against its original deadline so repeated `EINTR` results do not extend the caller's timeout.

### Class: EpollRegistration

#### Context and goals

##### Responsibility
`EpollRegistration` represents one live registration and controls changes to that registration's interest and token.

#### Constraints and strategy

##### Single lifecycle authority
The registration object provides the only modification operation; destroying its owning `std::unique_ptr` is the only deregistration operation.

#### Structure

##### Descriptor relationship
The registration refers to a borrowed descriptor and does not own or close that descriptor.

```mermaid
classDiagram
  class EpollRegistration
  class BorrowedDescriptor
  EpollRegistration --> BorrowedDescriptor : registers
```

#### Interfaces

##### C++ contract
`modify()` changes both readiness interest and the token associated with subsequent events.

```cpp
class EpollRegistration {
public:
    virtual ~EpollRegistration() = default;
    EpollRegistration(const EpollRegistration&) = delete;
    EpollRegistration& operator=(const EpollRegistration&) = delete;
    EpollRegistration(EpollRegistration&&) = delete;
    EpollRegistration& operator=(EpollRegistration&&) = delete;

    virtual void modify(EpollInterest interest, std::uint64_t token) = 0;

protected:
    EpollRegistration() = default;
};
```

#### Behavior

##### Registration update
The owning scheduler updates readiness interest through `modify()` and releases the registration by destroying its unique owner.

#### Cross-cutting concepts and decisions

##### Release authority
An active registration has exactly one `std::unique_ptr<EpollRegistration>` owner, which makes release and deregistration explicit.

#### Quality and risks

##### Descriptor ownership
Destroying a registration never closes the descriptor supplied to `LinuxEpoll::add()`.

### Class: NativeLinuxEpoll

#### Context and goals

##### Responsibility
`NativeLinuxEpoll` implements the abstract readiness wait using Linux epoll and the injected POSIX facade.

#### Constraints and strategy

##### Native dependency isolation
The implementation translates the project-owned interests and ready events to and from native epoll values without exposing those values through the public interface.

#### Structure

##### Native state ownership
`NativeLinuxEpoll` owns its epoll descriptor and internal state, while private registration objects hold weak references to that state.

```mermaid
classDiagram
  class NativeLinuxEpoll
  class NativeEpollState
  class NativeEpollRegistration
  NativeLinuxEpoll *-- NativeEpollState
  NativeLinuxEpoll ..> NativeEpollRegistration : creates
  NativeEpollRegistration --> NativeEpollState : weak reference
```

#### Interfaces

##### Native C++ contract
The native implementation exposes the project interface and an idempotent close operation for controlled teardown.

```cpp
class NativeLinuxEpoll final : public LinuxEpoll {
public:
    NativeLinuxEpoll();
    explicit NativeLinuxEpoll(std::shared_ptr<posix::Posix> posix_facade);
    ~NativeLinuxEpoll() override;

    std::unique_ptr<EpollRegistration> add(
        int file_descriptor, EpollInterest interest, std::uint64_t token) override;
    void wait(std::vector<EpollReadyEvent>& events,
              std::optional<std::chrono::milliseconds> timeout) override;

    [[nodiscard]] int native_handle() const noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    void close() noexcept;
};
```

#### Behavior

##### System-call translation
The implementation passes `EPOLL_CLOEXEC` creation and all `epoll_ctl` and `epoll_wait` calls through `posix::Posix`, translating non-interrupted failures to `std::system_error`.

#### Cross-cutting concepts and decisions

##### Idempotent close
`close()` exchanges the owned epoll descriptor with the closed sentinel and is safe to call more than once.

#### Quality and risks

##### Descriptor isolation
Closing `NativeLinuxEpoll` never closes the descriptors registered with it.

### Class: NativeEpollRegistration

#### Context and goals

##### Responsibility
`NativeEpollRegistration` represents a successful native registration and owns responsibility for best-effort deregistration.

#### Constraints and strategy

##### Safe epoll lifetime
The registration stores a weak reference to `NativeEpollState`, so it never dereferences state destroyed with its epoll instance.

#### Structure

##### State relationship
`NativeEpollRegistration` stores the borrowed descriptor and a weak state reference; it does not own the registered descriptor.

```mermaid
classDiagram
  class NativeEpollRegistration
  class NativeEpollState
  class BorrowedDescriptor
  NativeEpollRegistration --> NativeEpollState : weak reference
  NativeEpollRegistration --> BorrowedDescriptor : identifies
```

#### Interfaces

##### Registration operations
The private registration implements the public `modify()` operation and retains the token and interest associated with its kernel registration.

#### Behavior

##### Destruction and modification
Modification issues `EPOLL_CTL_MOD` while the epoll state is open, and destruction issues best-effort `EPOLL_CTL_DEL` only while that state remains available.

#### Cross-cutting concepts and decisions

##### Non-owning state
The weak state reference makes registration destruction safe after `NativeLinuxEpoll` has closed or been destroyed.

#### Quality and risks

##### No descriptor reuse access
An expired or closed state turns destruction into a no-op, preventing a stale registration from acting on a reused epoll descriptor.

## Interfaces

### Native implementation contract
The [NativeLinuxEpoll interface](#native-c-contract) implements `LinuxEpoll` using a `posix::Posix` facade and creates a private registration object for each successful addition.

### POSIX facade
The native implementation performs every production epoll system call through these facade operations.

```cpp
virtual int epoll_create1(int flags) = 0;
virtual int epoll_ctl(int epoll_fd, int operation, int file_descriptor,
                      epoll_event* event) = 0;
virtual int epoll_wait(int epoll_fd, epoll_event* events,
                       int maximum_events, int timeout) = 0;
```

### Scheduler contract
The scheduler-facing descriptor snapshot and readiness dispatch contract is defined by [EventLoopInterface](background_io.md#event-loop-interface-contract).

## Behavior

### Add and release registration
`add()` creates a registration only after `EPOLL_CTL_ADD` succeeds; destroying that registration attempts `EPOLL_CTL_DEL` if the epoll instance remains open.

```mermaid
sequenceDiagram
  participant S as Scheduler
  participant E as NativeLinuxEpoll
  participant P as posix::Posix
  S->>E: add(borrowed fd, interest, token)
  E->>P: epoll_ctl(EPOLL_CTL_ADD)
  P-->>E: success or error
  E-->>S: unique_ptr<EpollRegistration> or exception
  S->>E: destroy registration
  E->>P: best-effort epoll_ctl(EPOLL_CTL_DEL)
```

### Native event translation
The native implementation maps readable, writable, error, hangup, and peer-close flags to `EpollReadyEvent`, stores the token in `data.u64`, and uses level-triggered `EPOLLIN`/`EPOLLOUT` interests.

### Wait failures
`wait()` reuses an internal native-event buffer, shrinks the caller's event vector to the delivered count, retries `EINTR` while preserving a finite deadline, and throws `std::system_error` for other system-call failures.

## Cross-cutting concepts and decisions

### Registration ownership
The caller retains descriptor ownership, the epoll object owns only its `EPOLL_CLOEXEC` descriptor, and a registration retains a weak reference to internal epoll state so it can safely outlive the epoll object.

### Close behavior
Closing or destroying `NativeLinuxEpoll` closes only the epoll descriptor; it never closes registered descriptors, and an expired or closed state makes later registration destruction a no-op.

### Thread safety
The interfaces provide no thread-safety guarantee; callers serialize registration changes and waits according to their scheduler contract.

## Quality and risks

### Failure atomicity
A native registration constructor either completes one successful `EPOLL_CTL_ADD` or throws without returning a registration object.

### Testability
Mock `LinuxEpoll` and `EpollRegistration` implementations let scheduler consumers test readiness handling without Linux system calls.
