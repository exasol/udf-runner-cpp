# Asynchronous Logging Provider Design

## Purpose

This document defines the v2 `LoggingProvider`. It
replaces the direct `std::cerr` logging stub with a provider that accepts
concurrent stream-style producer calls, preserves complete records, filters
records before they reach output, and writes accepted records asynchronously.

The design preserves the `LoggingProviderIf` severity accessors. A component
receives a group-specific logging instance and continues to write through its
`std::ostream&` references, for example:

```cpp
logging_instance.debug() << "received frame " << frame_id << '\n';
```

The provider is a runner implementation facility. It does not change protocol
v2 wire rules or the worker-facing `LoggingProviderIf` interface.

## Scope and compatibility

`error()`, `warning()`, `notice()`, `debug()`, and `verbose()` retain their
signatures and severity meanings. `UDF_LOG_LEVEL` keeps its existing parsing:
only the single-character values `1` through `4` are valid; an unset or invalid
value selects level `1`.

`verbose()` remains disabled in release builds regardless of `UDF_LOG_LEVEL`.
The lazy helpers in `utils/log_utils.h` continue to use the existing
`is*Enabled()` checks, so disabled lazy messages do not construct their text.

The runner composition root owns one `LoggingProvider` logging service. It
creates group-specific `LoggingInstance` objects, which implement
`LoggingProviderIf`. An instance's immutable group is attached to every record
it emits. The group is not a stream manipulator and is not part of
`LoggingProviderIf`.

## Components and ownership

![Logging record flow](logging_record_flow.svg)

One `LoggingProvider` creates one shared `LogState` and one writer thread for
the process. `LogState` is the shared home for the filter and unbounded
`BlockingMpmcQueue<LogItem>`. Creating a `LoggingInstance` for `protocol`,
`socket`, or another group does not create another queue or another thread.

The root provider creates a `LoggingInstance` for each component group. The
instance stores only its group and a shared reference to `LogState`, then is
passed to existing code as a `LoggingProviderIf&`. The root provider must
outlive all instances that it created.

Each producer thread has its own stream and buffer. When a thread first calls,
for example, `protocol->debug()`,
`thread_local_stream(state, "protocol", severity)` creates that pair and
retains it in a cache local to that thread. A later `debug()` call on the same
instance and thread returns the same stream. Another thread gets a separate
stream and buffer, so the two threads never write into the same pending text.
The cache key includes the shared state, group, and severity.

The root provider, writer thread, every instance, and every live stream buffer
share ownership of `LogState`. Thus the filter and queue stay alive for as long
as a live buffer needs them. The cache identifies the state by shared ownership
rather than only its memory address, preventing a later provider from
accidentally reusing an old cache entry.

Producer buffers place complete `LogRecord` objects in the queue. During
shutdown, the root provider places a `Stop{accepted_records}` wake item in it.
Each record contains its severity, group, and text. The writer thread is the
queue's only consumer and writes one complete rendered record to `std::cerr` at
a time.

```cpp
enum class Severity { kError, kWarning, kNotice, kDebug, kVerbose };
enum class LogPhase { kOpen, kClosed };

struct LogRecord {
    Severity severity;
    std::string group;
    std::string text;
};

struct LogState {
    std::atomic<std::shared_ptr<const LogFilter>> filter;
    std::atomic<LogPhase> phase;
    std::atomic<std::size_t> active_commits;
    std::atomic<std::size_t> accepted_records;
    BlockingMpmcQueue<LogItem> queue;
    std::thread writer;

    [[nodiscard]] bool try_begin_commit();
    void end_commit();
};

class LoggingProvider final {
public:
    explicit LoggingProvider(LogFilter filter = default_filter());
    ~LoggingProvider();

    [[nodiscard]] std::unique_ptr<LoggingProviderIf> create_instance(std::string group);
    void set_filter(LogFilter filter);

private:
    std::shared_ptr<LogState> state_;
};

class LoggingInstance final : public LoggingProviderIf {
public:
    std::ostream& error() override;
    std::ostream& warning() override;
    std::ostream& notice() override;
    std::ostream& debug() override;
    std::ostream& verbose() override;
    [[nodiscard]] bool isNoticeEnabled() const override;
    [[nodiscard]] bool isDebugEnabled() const override;
    [[nodiscard]] bool isVerboseEnabled() const override;

private:
    std::shared_ptr<LogState> state_;
    std::string group_;
};
```

For example, a production composition root creates the service once and hands
instances to individual components:

```cpp
LoggingProvider logging;
auto protocol_logging = logging.create_instance("protocol");
auto socket_logging = logging.create_instance("socket");

CallerThreadSocketConnectionAcceptor acceptor(*socket_logging);
protocol_logging->debug() << "received frame " << frame_id << '\n';
```

The sketch omits only internal variant and cache types; it shows the ownership
contract. `LoggingProvider` and `LoggingInstance` are non-copyable and
non-movable.

## Record construction

Each `QueueStreamBuf` holds the `LogState`, one severity, and a pending text
buffer. It receives stream output as follows:

- `xsputn()` scans every character of a bulk write and commits immediately
  after each newline.
- `overflow()` accepts one character and applies the same newline rule.
- `sync()` commits pending text, implementing `flush()` and `std::endl`.
- A newline is a delimiter, not part of the stored `LogRecord::text`.

For example, writing `"first\\nsecond\\n"` emits two records, `first` and
`second`. Writing `"first"` emits nothing yet; a later newline or flush emits
that pending text. Destruction of a thread-local cache entry commits any
pending text so that a thread does not silently abandon it during normal
thread-local cleanup. An empty pending buffer does not create a record.

Record boundaries reset only the pending text for that stream. They do not
reset or alter the instance group: every record from the `protocol` instance
has group `protocol`.

```cpp
bool QueueStreamBuf::commit_record()
{
    if (pending_.empty()) return true;
    if (!state_->try_begin_commit()) {
        pending_.clear();
        return true;
    }
    const auto finish = std::scope_exit([&] { state_->end_commit(); });

    const auto filter = state_->filter.load();
    if (filter->allows(severity_, group_)) {
        LogRecord record{severity_, group_, std::move(pending_)};
        if (!state_->queue.enqueue(std::move(record))) {
            return false;
        }
        state_->accepted_records.fetch_add(1, std::memory_order_release);
    }
    pending_.clear();
    return true;
}
```

`xsputn()` stops at a failed commit, `overflow()` returns `traits_type::eof()`,
and `sync()` returns `-1`. The associated `std::ostream` therefore sets
`badbit` and throws `std::ios_base::failure` when its exception mask requests
it. A false return from `enqueue()` is an allocation failure, not a normal
dropped record, and is handled explicitly through that stream failure path.
The pseudocode illustrates this contract rather than the full stream-buffer
bookkeeping.

## Filters

`LogFilter` is immutable after publication. It contains a severity mask and an
enabled-group set. Producers atomically load its shared immutable snapshot at
record commit time, so they do not acquire a mutex shared with other producers
or the writer.

`allows(severity, group)` first requires an enabled severity and then applies
the group rule:

- An empty enabled-group set permits every group, including the empty
  (ungrouped) group.
- A non-empty enabled-group set permits only exact members; it therefore
  excludes the empty group unless the empty string is explicitly present.

### Configuration

The root provider reads its initial filter once during construction. The
existing `UDF_LOG_LEVEL` environment variable selects the enabled severity
range. `UDF_LOG_GROUPS` selects groups: when it is unset or empty, all groups
(including the empty group) are enabled; otherwise it is a comma-separated
allowlist of exact group names, for example `protocol,socket`. Whitespace
around a name is ignored. An empty item, such as in `protocol,,socket`, is
invalid configuration and selects the default all-groups behavior.

There is no logging configuration file and no automatic configuration reload.
A composition root or test that already has configuration in another form may
instead pass a fully constructed `LogFilter` to `LoggingProvider`. It may later
apply a replacement filter with `set_filter()`. Each replacement is shared by
every `LoggingInstance` created by the provider.

The provider evaluates this predicate before queue insertion. Disabled records
consume neither queue capacity/memory nor writer time. Filter updates create
and atomically publish a fresh snapshot; they can allocate because updates are
infrequent. A committed record uses the snapshot it loaded, so it may reflect
either side of a concurrent update but never a partially modified filter.

## Rendering and writer lifecycle

The writer renders levels using uppercase labels: `ERROR`, `WARNING`,
`NOTICE`, `DEBUG`, and `VERBOSE`. A grouped debug record has the form
`[DEBUG][protocol] message`; the existing source and thread information follows
the tags according to the logging utility's formatting rules. An empty group is
rendered as an ungrouped record rather than as a fabricated group.

The writer blocks waiting for queue items and writes each accepted `LogRecord`.
The underlying MPMC queue does not establish one global ordering across
concurrent producers, so the writer never treats the order in which it sees a
stop item as proof that every record has been drained. Instead, the stop item
carries the final number of accepted records and the writer exits only after it
has written that many records. Provider destruction may wait for output I/O;
producer logging calls do not.

Thread-local streams can keep `LogState` alive after provider destruction, but
they are not valid for further caller use once the provider begins shutdown.
The shutdown sequence below defines the atomic admission protocol that prevents
late commits without adding a producer-side mutex.

```mermaid
sequenceDiagram
    participant P as Producer thread
    participant B as QueueStreamBuf
    participant F as LogFilter snapshot
    participant Q as LogState queue
    participant W as Writer thread
    participant E as stderr

    P->>B: debug() << "frame 7\\n"
    B->>B: append and find newline
    B->>F: load snapshot and allows(DEBUG, "protocol")
    alt record enabled
        B->>Q: enqueue complete LogRecord
        Q->>W: dequeue record
        W->>E: one rendered write
    else record disabled
        B->>B: discard complete record
    end
    Note over P,W: Shutdown drains accepted records before the writer joins
```

## Shutdown

![Logging shutdown sequence](logging_shutdown.svg)

Root-provider destruction is a coordinated, two-phase operation. Its
caller-side precondition is that every `LoggingInstance` created by the root
has been destroyed and all callers have stopped using streams obtained from
those instances. In particular, a caller does not retain a stream reference and
write to it concurrently with, or after, root-provider destruction. The
provider does not make that invalid lifetime pattern safe by locking every
producer write.

The provider performs shutdown in this order:

1. It atomically changes `LogState::phase` from open to closed. A stream buffer
   reaching a newline or `sync()` after this point clears its pending text and
   does not enqueue a record.
2. It waits until `active_commits` becomes zero. A producer enters that counter
   only after observing an open phase and rechecks the phase after entering;
   therefore every producer that can still enqueue is counted before shutdown
   takes its final count.
3. It reads `accepted_records` and enqueues `Stop{accepted_records}`. The stop
   item wakes the writer; it is not an ordering barrier. If this enqueue fails,
   destruction terminates rather than silently losing the shutdown signal and
   blocking forever.
4. The writer exits only after it has rendered the count carried by the stop
   item. It continues consuming records even if it dequeues the stop item
   before another record from a concurrent producer.
5. The destructor joins the writer before releasing its own `shared_ptr` to
   `LogState`.

The phase gate, active-commit counter, and accepted-record counter use atomic
operations only; producers do not acquire a shared mutex. A record consequently
has one unambiguous result: it is accepted and included in the shutdown count,
or it is rejected after shutdown begins. Queue dequeue order cannot make the
writer exit before all accepted records are rendered.

The producer admission operation increments `active_commits`, then rechecks
`phase` before it commits. If shutdown closed the phase between those two
operations, it decrements the counter and rejects the record. This recheck
prevents shutdown from observing zero active commits while a producer is about
to enqueue.

A thread-local stream may outlive the provider because it retains shared
ownership of `LogState`. That ownership exists only to make its eventual
destruction safe; it does not keep the writer alive or extend the provider's
logging lifetime. If such a buffer still holds unterminated text when it is
cleaned up after the close transition, it discards that text. A caller that
requires the text to be emitted commits it with a newline or `flush()` before
the provider begins destruction.

The provider destructor may block while the writer finishes output. Ordinary
producer calls do not wait for output I/O; they only construct, filter, and
enqueue complete records while the state remains open.

## Failure handling and limits

The queue is unbounded: this design intentionally does not drop accepted
records because a capacity was reached. It can therefore consume memory faster
than the writer drains it under sustained overload. Memory allocation failure
is exceptional and is surfaced by the stream/queue operation rather than
silently converted into a normal log drop.

The design does not define recovery from a terminal `stderr` write failure.
The writer does not return failures to producers because it runs asynchronously;
the process's standard stream error state remains the observable output
failure mechanism. This ticket does not add a logging-reconfiguration API or a
bounded/backpressure policy.

## Verification contract

Tests cover the following observable behavior:

- concurrent producer threads generate complete, non-interleaved records with
  their original level and group;
- bulk writes, multiple newlines, `flush()`, and `std::endl` establish the
  specified boundaries, while unterminated text remains pending until a commit
  or thread-local cleanup while the provider remains open;
- group and severity filtering occurs before enqueue, including the empty and
  non-empty group-allowlist cases;
- an `enqueue()` allocation failure makes the affected stream fail and is never
  counted or treated as an intentional dropped record;
- `UDF_LOG_LEVEL` and `UDF_LOG_GROUPS` parsing, lazy logging, and release-build
  verbose suppression retain their specified behavior;
- shutdown accepts no later records, drains every already accepted record even
  when the queue dequeues its stop item out of producer order, and joins the
  writer; pending text cleaned up after shutdown starts is discarded; and
- producer calls do not wait for writer output I/O.
