## Summary


## Bug Fixes

n/a

## Features / Enhancements

 - #148: Specified the background-thread event loop and scheduler-facing C++ interfaces, per-Context allocator pools,
   message-buffer release ownership, waitable-queue notification, and dedicated-thread ownership
 - #132: Implemented v2 stream registry, context dispatch, and call/control stream state
 - #139: Defined a v2 thread abstraction and factory for background threads, with an owning native-thread facade and failure-recovery tests included in coverage
 - #73: Added v2 logging utilities with configurable severity levels and Debug-build traces
 - #134: Added v2 Arrow run-end and range-run helpers with lazy iterators, range-run slice support, and fuzz regressions
 - #109: Added v2 stream management specification
 - #119: Added transport-neutral v2 connection acceptance with Unix socket support
 - #86: Added a RAII Linux epoll abstraction with injectable POSIX operations
 - #90: Added an injectable POSIX API wrapper for Unix-domain socket operations
 - #71: Documented the v2 runner architecture, worker-facing context interface, and background I/O design
 - #70: Added the v2 UDF protocol design and validation artifacts
 - #61: Added stacktrace-aware exceptions and assertions to v2
 - #54: Added v2 socket-library interface design
 - #75: Added the v2 Unix-domain stream socket library
 - #32: Added clang tidy to v2
 - #36: Added developer guide for clang-tidy and clang-format
 - #38: Added SonarQube Public
 - #49: Added Bazel-based fuzzing for v2

## Refactorings

* #125: Added a Lima-derived Podman build container for reproducible v2 Bazel builds
* #121: Replaced direct FlatBuffer types in v2 message views with mockable, serialization-independent typed view wrappers
* #111: Simplified v2 message-view presence APIs, split flow-control reset from send budget, removed builder encoding views, and retained control capabilities and call/control payloads in builder messages
* #44: Extracted WaitableQueue eventfd notifications into a reusable component
* #95: Routed POSIX APIs of socket-abstraction and Linux eventfd through POSIX facade

## Internal

- #160: Specified v2 EventLoop transport components, split outbound enqueue and selection sequences, inbound
  receive pipeline and call-state sequences, defined a per-message `IncrementalReceiver` that coordinates the frame
  and inline-buffer readers for one complete message, moved allocator acquisition and
  lifetime-policy lookup to its factory, and documented `InboundMessageReceiver` as the reader lifecycle owner,
  extracted inbound message handling, and split the EventLoop design into overview, write-path, and read-path
  documents with readiness pseudocode, a C++ pseudocode sketch for `CallOutboundState::admit()`, explicit first-error
  storage, queued `CloseConnection` shutdown, write-path sections ordered as dispatch, selector, then call state, and
  inbound Arrow pool buffers with collection-level allocator lifetime ownership, allocator-backed frame storage
  retained by `DecodedFrame` without copying and with a custom deleter that always holds its releaser, added one
  EventLoop exception-to-`ErrorInfo` boundary for inbound failures, and documented
  allocator-pool lifetime contracts at the EventLoop boundary. Split the IncrementalReceiver success path from the
  common inbound lifecycle sequence, which shows factory creation, `WouldBlock` retention, and terminal-result handling;
  moved frame decoding into `IncrementalFrameReader` and typed inbound-message construction into
  `IncrementalInlineBufferReader`;
  moved length-prefix accumulation, validation, and frame allocation from `IncrementalReceiver` into
  `IncrementalFrameReader`;
  split the IncrementalReceiver sequence into reader handoff, frame-reader, and inline-buffer-reader diagrams, and
  documented vectorized inline-buffer reads;
  extracted the per-message reader details into a dedicated IncrementalReceiver design document;
  limited the EventLoop overview to directly used components and added component tables to the write, read, and
  IncrementalReceiver design pages;
  introduced `OutboundMessageSender` to own outbound selection, encoding, and transmission progress behind an
  EventLoop-facing facade, routing call registration and peer credit through it, and converting outbound failures
  through the EventLoop exception boundary;
  kept writable readiness as a per-write hint in the sender, configured each call state with
  `max_record_batch_slice_bytes` at construction, injected selector and active-transmission interfaces for sender
  testing, separated encoding into an `EncodedTransmission` value from active write progress, and bound the borrowed
  socket to `SocketActiveTransmissionFactory` rather than `OutboundMessageSender`, with a mockable
  `ActiveTransmissionFactoryInterface` between them; updated root agent guidance to prefer directly available and
  isolated host tools, then supported Podman containers, before using Lima;
  collapsed call-type branches in the common inbound overview while retaining the message-specific detail sequences;
  placed Socket after both incremental readers in the message-read sequence; and removed the receiving-components
  diagram. Extracted prefix accumulation, frame allocation and read progress, and frame decoding into
  `IncrementalFrameReader`, and inline-buffer plan,
  allocation, and read progress into `IncrementalInlineBufferReader`. `IncrementalReceiver` uses a per-message helper
  factory to create the frame reader at message start and the inline-buffer reader when its plan is available, while
  retaining message-stage orchestration.
- #157: Documented how BackgroundThreadImpl schedules and delegates work to EventLoop.
* #143: Added a repository skill for writing design specifications with diagrams and focused C++ sketches
* #111: Added parallel v2 regular-test Nox and CI runs for ASan, UBSan, and Valgrind
* #111: Added independent Nox and CI jobs for v2 clang-tidy, clang-format, coverage, and Sonar analysis
* #111: Split v1 and v2 Bazel checks into dedicated CI workflows
* #111: Fixed v1 CI to select Bazel 8.8.2 and resolved new Sonar ownership and escape-sequence findings
* #111: Fixed Lima Mull provisioning by installing the pinned LLVM 22 package
  directly from its verified release artifact
* #70: Removed the standalone JSON schema validation script and its dedicated CI workflow
* #60: Added Mull mutation testing workflow and report-viewing documentation
  for v2; targets without generated mutants now produce warnings instead of
  failing the workflow, and separated Linux EventFd code and factory-based
  Linux queue construction from the generic waitable-queue mutation target;
  updated artifact uploads to the Node.js 24-compatible action version
* #64: Added GoogleTest, GoogleMock, and Google Benchmark support for v2 tests
* #57: Defined and enforced public v2 C++ coding style
* #51: Added agent and contributor guidance for v1/v2 development, SLC workflows, CI testing, and PR conventions
* #56: Restructured the developer guide and synchronized agent guidance
* Updated Poetry dependencies and added developer guide and added .gitignore
* Updated mull checks workflows to use Ubuntu 26.04 and unified clang tool usage
