---
name: write-spec
description: Write or revise hierarchical design specifications in this repository, including component boundaries, behavior, diagrams, and language-shaped interfaces.
---

# Write a design spec

Inspect the relevant design documents and implementation boundaries before writing. Identify the design's system, component, and class hierarchy, and use the repository's terminology consistently. Apply the structure in [Design structure](references/design-structure.md) to the overview, each component, and each class or subcomponent.

## Hierarchy and ownership

- Use one overview file for the design and one file for each component. The overview lists and links the components; each component file documents its own boundary and links to its child components.
- Document classes and non-component subcomponents as subsections in their owning component file. Give each subsection the same design headings as the overview and component files.
- Describe a component's children through their interfaces. Link to the authoritative child interface contract; do not describe the child's internals in the parent. A small leaf component with no meaningful internal decomposition may describe its implementation directly.
- Record each fact and decision in one authoritative location. Link to it from other sections and files instead of repeating it. Component-specific facts and decisions belong to that component; system-wide ones belong in the overview.
- Give each concern its own descriptive subsection heading so it has a stable link target. Put exactly one prose paragraph under each concern heading; split a second concern into another heading instead of adding another paragraph.
- Link to the exact concern heading that owns a fact or decision. Keep diagrams, interface declarations, and code sketches under their own descriptive headings, with at most one explanatory paragraph per heading.

## Models and interface notation

- Include a focused structure diagram in each Structure section, using a component diagram or class diagram appropriate to that level.
- In each Behavior section, choose the representation that makes the behavior clear: sequence or interaction diagram, data-flow diagram, activity or state diagram, or near-pseudocode. Use concrete participant and event names consistently.
- Describe interfaces and classes in notation close to the implementation language. For C++, use concise C++ declarations and focused code sketches. For another language, use that language's idioms. Keep declarations, prose, and diagrams consistent; explain any simplification that could mislead the reader.
- Use Mermaid for diagrams. Keep a standalone diagram's `.mmd` source and matching rendered `.svg` beside the spec.

## Source-control references

- Do not include references to this repository's pull requests or commits in design specs. This includes PR numbers, commit hashes, links to PR or commit pages, and change-history descriptions; it applies to prose, diagrams, and code sketches.
- External-project PR or commit references are opt-in. If the user supplies an external PR or commit as context without explicitly asking to reference it, ask whether they want it cited. Include it only after the user confirms.
- Keep design rationale in the design's authoritative decision or concern section. Keep change tracking in the repository's PR, commit history, and changelog.

Describe the intended design as an existing system, using declarative present tense. State observable behavior and settled decisions rather than implementation tasks. Do not include TODO lists, roadmaps, or instructions to future implementers.

Read the resulting design from overview through component and class sections. A reader should be able to follow ownership, interfaces, interactions, and relevant failure or shutdown behavior by following links to each authoritative description.
