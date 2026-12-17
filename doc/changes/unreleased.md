## Summary


## Bug Fixes

- #174: Made debug assertions inactive under `NDEBUG` and added an always-on assertion variant; audited existing v2 assertion call sites.

## Features / Enhancements

 - #148: Specified the background-thread event loop and scheduler-facing C++ interfaces, per-Context allocator pools,
   message-buffer release ownership, waitable-queue notification, and dedicated-thread ownership
 - #132: Implemented v2 stream registry, context dispatch, and call/control stream state
 - #139: Defined a v2 thread abstraction and factory for background threads, with an owning native-thread facade and failure-recovery tests included in coverage
 - #73: Added v2 logging utilities with configurable severity levels and Debug-build traces
 - #142: Defined the v2 thread-safe asynchronous logging provider, including severity filtering and shutdown behavior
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

* #189: Moved moodycamel queue wrappers into a dedicated `third_party/moodycamel` subdirectory
* Disabled Aspect ruleset usage telemetry
* #170: Restricted borrowed Arrow record-batch access to the RecordBatchAccess friend class
* #117: Specified pool-safe ownership and conversion between ArrowArrayWrapper and RecordBatchWrapper
* #125: Added a Lima-derived Podman build container for reproducible v2 Bazel builds, pinned to Bazel 8.9.0
* #121: Replaced direct FlatBuffer types in v2 message views with mockable, serialization-independent typed view wrappers
* #111: Simplified v2 message-view presence APIs, split flow-control reset from send budget, removed builder encoding views, and retained control capabilities and call/control payloads in builder messages
* #44: Extracted WaitableQueue eventfd notifications into a reusable component
* #95: Routed POSIX APIs of socket-abstraction and Linux eventfd through POSIX facade

## Internal

* #179: Standardized the design-spec skill with recursive, linkable concern headings, component interface boundaries, diagram and language-shaped interface guidance, and source-control reference rules
* Build prerequisites before refreshing the v2 compilation database
* #174: Kept the scoped assertion test override out of the public v2 header
* #150: Added Hedron's Bazel compile commands extractor to v2 and documented
  generating `compile_commands.json`
* #157: Documented how BackgroundThreadImpl schedules and delegates work to EventLoop.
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
