# BackgroundThreadImpl and EventLoop Interaction

## Purpose and boundary

This document traces the calls between `BackgroundThreadImpl`, its dedicated thread, and `EventLoop`. It complements
the [background-thread design](background_thread_design.md), which owns the queue, descriptor, readiness, and shutdown
contracts. It does not add an API or redefine those contracts. The v2 runner documents describe the intended design;
they do not claim that these components are already implemented.

The interaction is split into worker-thread and background-thread diagrams so their concurrent call paths remain
separate.

### Worker thread

The [worker-thread Mermaid source](background_thread_worker_interaction.mmd) is the source of truth for this diagram.

![Worker-thread calls through Context and BackgroundThreadImpl](background_thread_worker_interaction.svg)

### Background thread

The [background-thread Mermaid source](background_thread_scheduler_interaction.mmd) is the source of truth for this
diagram.

![BackgroundThreadImpl scheduler calls to EventLoop](background_thread_scheduler_interaction.svg)

## Participants and call directions

`ContextManager` constructs the event loop and its `BackgroundThreadImpl` wrapper. The wrapper owns the loop, a
`LinuxEpoll`, its registrations, and a `Thread` created by `ThreadFactory`. The event loop owns the socket and message
queues. The thread task runs the wrapper's scheduler; the scheduler accesses `EventLoop` directly, while Context-facing
operations enter through `BackgroundThreadImpl` and delegate to the loop.

There are two call paths:

- **Scheduler path:** `BackgroundThreadImpl::run_scheduler()` obtains descriptor and deadline snapshots, waits through
  `LinuxEpoll`, then passes readiness events to `EventLoop`.
- **Worker and Context path:** the worker invokes Context operations such as enqueue and `wait_until()`. Context then
  forwards enqueue, wait, dequeue, and shutdown operations through `BackgroundThreadImpl` to `EventLoop`. The loop's
  queues transfer messages between Context and socket processing.

The worker path runs on the worker's thread while `run_scheduler()` runs on the dedicated background thread. These
paths proceed concurrently: outbound queue notifications wake the scheduler, and inbound queue entries wake a
worker-side `wait_until()`.

The scheduler does not call Context-facing methods to reach the event loop. Context does not access the scheduler,
epoll registrations, socket, or queues directly.

## Startup and readiness cycle

Construction creates the event loop, epoll instance, registrations container, and thread task without starting the
thread. `ContextManager` starts the thread only after the loop and both queue endpoints are initialized. The task then
runs the scheduler on the dedicated thread.

Each scheduler cycle follows this order:

1. Read `EventLoop::descriptor_snapshot()` and reconcile its descriptors with the owned epoll registrations. A new
   descriptor gets a registration; changed readiness interests or tokens update the registration; a removed
   descriptor loses its registration.
2. Read `EventLoop::get_next_deadline()` and convert it to the relative wait timeout expected by `LinuxEpoll::wait()`.
   No deadline means an indefinite readiness wait.
3. Wait for readiness or timeout. A finite timeout with no returned events is a timer wakeup.
4. Call `EventLoop::dispatch_ready_events()` with the returned events. On a timer wakeup, pass an empty event span so
   the loop can process expired transport deadlines.
5. Refresh the descriptor snapshot and deadline before waiting again.

The descriptor token returned in each `EpollReadyEvent` identifies the event-loop descriptor that became ready. The
scheduler preserves readiness flags and tokens; `EventLoop` decides whether to read, write, process queue notification,
or handle a terminal socket condition. It updates readiness interests when pending writes or other transport state
change. Detailed event ordering, non-blocking I/O, queue wakeup races, and framing behavior remain in the
[background-thread design](background_thread_design.md#event-loop-descriptor-contract).

The event loop drains outbound queue notifications and messages according to its queue contract. An outbound enqueue
wakes the scheduler through the queue's eventfd; the scheduler does not treat notification counts as message counts.
Inbound verified messages and terminal results are published to the inbound queue, where a waiting Context can wake.
If allocating an inbound entry or growing queue storage fails, publishing it throws `std::bad_alloc`; the queue does
not return `false` or restore a moved message to its caller.

## Context-facing delegation

The wrapper forwards Context-facing operations to the event loop. The calls preserve the ownership rules defined by
the [background-thread design](background_thread_design.md#context-facing-interface):

| Context operation | Event-loop work | Result crossing the boundary |
| --- | --- | --- |
| Enqueue outbound messages | Place accepted messages on the outbound queue | Ownership transfers only on success |
| Wait for inbound work | Wait on the inbound queue until work or the supplied deadline | Return inbound availability, shutdown, deadline expiry, or the latched error |
| Dequeue inbound messages | Remove currently available queue entries | Transfer verified messages to Context; latch terminal entries internally |
| Request shutdown | Begin transport shutdown using Context's absolute deadline | The loop completes the close exchange or expires the deadline |

For worker-initiated close, Context first enqueues `CloseConnection` through the normal outbound message path, then calls
`request_shutdown(deadline)` to bound the close exchange. The shutdown request supplies the deadline; it does not
enqueue another protocol message.

The wrapper stages an inbound message when `wait_until()` observes it, so the following dequeue returns that message
before draining further available entries. Terminal results wake the same inbound wait and never become protocol
messages. See the authoritative [Context-facing contract](background_thread_design.md#context-facing-interface) for
the complete queue-entry and message-view rules.

## Shutdown and failure handoff

Context requests shutdown through the wrapper. The event loop owns the close exchange and transport deadline; the
scheduler continues waiting and dispatching socket readiness or timer wakeups while that exchange is active. Once the
loop's shutdown is complete, its scheduler task returns. `BackgroundThreadImpl` joins the thread before releasing the
event loop, socket, registrations, or queue endpoints. A timed-out join does not detach the task or release state it
may still access; see the [thread join contract](thread_factory_design.md#join-contract).

The event loop latches the first transport or protocol failure, stops ordinary I/O, and publishes a terminal result to
the inbound queue. A blocked Context wait wakes through that queue and observes the error without receiving a
synthetic protocol message. Errors from the epoll wait itself follow the `LinuxEpoll` and `Thread` contracts; this
design does not define an additional conversion from a scheduler exception to a Context error.

The current conceptual `EventLoopInterface` specifies descriptor snapshots, readiness dispatch, and deadlines, but
does not name a separate completion-query call for the scheduler. This document therefore specifies the required
lifecycle outcome (the scheduler task returns after loop shutdown) without inventing a new interface method or
encoding for that completion signal.

## Scheduler sketch

The sketch shows the calls and their order. `scheduler_lifecycle_active` represents the loop's lifecycle condition;
it is not a named method in the current conceptual interface. Registration reconciliation and timeout conversion are
omitted here because their contracts are described in the [epoll design](epoll_design.md) and the
[background-thread design](background_thread_design.md).

```cpp
void BackgroundThreadImpl::run_scheduler()
{
    while (scheduler_lifecycle_active) {
        refresh_registrations(event_loop->descriptor_snapshot());
        const auto timeout = timeout_until(event_loop->get_next_deadline());

        std::vector<EpollReadyEvent> events(maximum_events);
        epoll->wait(events, timeout);

        // An empty vector also dispatches timer wakeups.
        event_loop->dispatch_ready_events(events);
    }
}
```
