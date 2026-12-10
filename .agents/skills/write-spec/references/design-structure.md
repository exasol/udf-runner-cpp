# Design structure

Use the same fixed headings for the design overview, each component, and each class or non-component subcomponent. This is a compact, recursive structure inspired by arc42: context and goals, constraints and strategy, building blocks, runtime behavior, cross-cutting concepts, decisions, quality, and risks.

The seven shared headings stay present at every level and act as grouping headings. Put prose only under descriptive concern headings nested below them. Each concern heading is a direct link target and has exactly one prose paragraph; a second concern or fact gets a separate heading. Use `Not applicable` only when it helps establish that a shared concern was considered.

Link to the exact concern heading that owns a fact or decision, including across files. Do not repeat its explanation elsewhere. Diagrams, interface declarations, and code sketches belong under their own descriptive headings; each such heading has at most one explanatory prose paragraph alongside the artifact.

## Shared headings

1. **Context and goals** — purpose, scope, users or collaborators, and the outcome this node supports.
2. **Constraints and strategy** — relevant technical or organizational constraints and the approach chosen to satisfy them.
3. **Structure** — responsibilities, containment, dependencies, and ownership. Include a focused component or class diagram appropriate to the level.
4. **Interfaces** — external contracts and child-component contracts. Show interfaces or class declarations in notation close to the implementation language. A parent describes how it uses a child through the child's interface and links to the child's authoritative contract.
5. **Behavior** — runtime scenarios, ordering, state changes, data movement, and failure behavior. Choose a sequence or interaction diagram, data-flow diagram, activity or state diagram, or near-pseudocode for each concern.
6. **Cross-cutting concepts and decisions** — concepts and decisions that apply at this level. Put each decision at its authoritative level and link to it from other levels.
7. **Quality and risks** — relevant quality requirements, failure limits, and known risks.

The overview owns system-wide facts and decisions. A component owns facts and decisions about its boundary and implementation. A class section owns class-level facts. Parents link to the exact child interface concern and child design file without restating the child's contracts or internals. A small leaf component with no meaningful internal decomposition may describe its implementation directly.

Diagrams and code sketches make the authoritative design easier to understand; they are not separately maintained explanations. Use the same names, interfaces, states, and events as the authoritative text.

## File layout

Keep the design under its established design directory. Use an overview plus one file per component; use component names for filenames. Classes and subcomponents that are not independent components remain subsections in their owning component file.

```text
<design>/
  README.md                 # overview, using the shared headings
  connection_acceptor.md    # component, using the shared headings
  worker_pool.md            # component, using the shared headings
  diagrams/                 # optional standalone .mmd and matching .svg files
```

The overview's Structure section links to each component file. A component's Structure section lists its child components and classes; link each independent child component to its own file. The Interfaces section links to the authoritative child interface. Do not reorganize unrelated existing design documents just to adopt this layout; use the layout when creating a design or explicitly revising one.

## Markdown skeleton

Use the shared section headings at each level, then add a descriptive heading for each concern. The example shows a component file and a class subsection. Concern heading text should be specific enough to work as a direct Markdown link target.

````markdown
# ConnectionAcceptor

## Context and goals

### Purpose
ConnectionAcceptor accepts one transport connection and transfers it to the worker scheduler.

### Scope
ConnectionAcceptor owns acceptance and handoff; [WorkerPool's scheduling responsibility](worker_pool.md#scheduling-responsibility) is defined in its own design.

## Constraints and strategy

### Transport boundary
ConnectionAcceptor exposes an accepted connection without exposing the transport-specific address type.

## Structure

### Component relationships
ConnectionAcceptor submits each accepted connection through the scheduler-facing interface shown in the diagram.

```mermaid
classDiagram
  class ConnectionAcceptor
  class ConnectionHandler
  ConnectionAcceptor --> ConnectionHandler
```

### Class: AcceptedConnection

#### Context and goals

##### Responsibility
AcceptedConnection represents one connection that has completed transport acceptance.

#### Constraints and strategy

##### Descriptor ownership
AcceptedConnection owns the connected descriptor until `take_socket()` transfers it.

#### Structure

##### Socket relationship
AcceptedConnection transfers one socket to its consumer.

```mermaid
classDiagram
  class AcceptedConnection
  class Socket
  AcceptedConnection --> Socket
```

#### Interfaces

##### C++ contract
The interface expresses descriptor transfer with unique ownership.

```cpp
class AcceptedConnection {
public:
    virtual ~AcceptedConnection() = default;
    virtual std::unique_ptr<Socket> take_socket() = 0;
};
```

#### Behavior

##### Socket handoff
When the worker requests the socket, AcceptedConnection transfers ownership once and no longer owns the descriptor.

#### Cross-cutting concepts and decisions

##### Ownership decision
The ownership rule is authoritative here; parent descriptions link to this heading rather than restating it.

#### Quality and risks

##### Repeated transfer
The interface prevents a second ownership transfer by returning an empty owner after the first call.

## Interfaces

### Scheduler handoff
ConnectionAcceptor submits accepted connections through the [WorkerPool interface](worker_pool.md#workerpool-interface).

## Behavior

### Accept and submit
The accept loop produces a connection, then submits it to the worker scheduler in acceptance order.

```mermaid
sequenceDiagram
  participant A as ConnectionAcceptor
  participant P as WorkerPool
  A->>P: submit(accepted connection)
```

## Cross-cutting concepts and decisions

### Transport-neutral acceptance
The transport-neutral boundary applies to this component and is defined here.

## Quality and risks

### Handoff failure
If scheduler submission fails, ConnectionAcceptor retains or closes the accepted connection according to the handoff contract.
````

Each concern paragraph is intentionally short and independently linkable. Grouping headings such as the component name, class name, and seven shared sections contain no prose. Diagrams and code belong under the concern heading they illustrate; create a separate concern heading if they address another concern. Do not add a separate class file unless that class is itself treated as a component.
