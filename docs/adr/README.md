# Architecture Decision Records (ADRs)

This directory records **significant** architecture/design decisions for `combolite-core` — one
short, immutable record per decision: context, the decision, alternatives, and consequences. ADRs
are append-only: supersede an old one with a new record rather than rewriting history.

File a new ADR when a change establishes or alters a trust boundary, a public contract (on-disk /
wire format, the public C99 API), the memory model, crash-safety guarantees, or another choice a
future contributor would otherwise have to re-derive.

> **Code-flow diagrams:** granular, code-backed visual docs of each resolved epic's subsystem live
> in [`docs/diagrams/`](../diagrams/index.html) (ADR-0009 key pipeline, the pager subsystem, and the
> ADR-0010/0012 async serving layer). Regenerated per the archify-after-every-epic rule.

## Format

Use the template below; number sequentially (`NNNN-kebab-title.md`). Status is one of
`Proposed` / `Accepted` / `Superseded by ADR-XXXX` / `Deprecated`.

```markdown
# ADR-NNNN: <title>

- **Status:** Accepted
- **Date:** YYYY-MM-DD
- **Supersedes / Superseded by:** <ADR-XXXX | —>

## Context
<the forces at play; what problem/constraint this addresses>

## Decision
<what we decided, stated plainly>

## Alternatives considered
<options weighed, and why they were not chosen>

## Consequences
<results, trade-offs, follow-ups; what becomes easier/harder>
```

## Index

| ADR | Title | Status |
|---|---|---|
| [0001](0001-record-architecture-decisions.md) | Record architecture decisions | Accepted |
| [0002](0002-no-heap-caller-owned-memory-model.md) | No heap in the core; caller-owned buffers | Accepted |
| [0003](0003-decimal-downsample-avg-rounding.md) | Exact DECIMAL downsample aggregation and AVG rounding | Accepted |
| [0004](0004-reconciled-write-set-ring.md) | Reconciled-write-set ring to narrow the commit collision gate | Accepted |
| [0005](0005-audit-residual-emit-and-serialize.md) | Audit residuals — REVISION/BATON emit sites and single-writer chain serialization | Accepted |
| [0007](0007-pager-page-format-evolution.md) | Pager page-format evolution — compact-AEAD, overflow extents, zoned-file commitment | Accepted |
| [0008](0008-zoned-file-variable-page-sizes.md) | Zoned file — true per-store / variable page sizes (C1 resolution + C2 allocator + C3 per-store API) | Accepted |
| [0009](0009-order-preserving-keys-and-collation.md) | Order-preserving keys for composite types (decimal/array/object/vector) and collation | Accepted |
| [0010](0010-async-multithreaded-serving-layer.md) | Async, multithreaded serving layer above the embeddable core (sibling module; JEV-enforced) | Accepted |
| [0011](0011-opaque-public-facade.md) | Opaque public facade (heap-backed) for consumers that can heap; white-box core stays private | Superseded by 0012 |
| [0012](0012-dual-build-core-and-direct-consumption.md) | Dual-build core (embeddable default + concurrent flagged) + direct src consumption; supersedes 0010 boundary & 0011 facade | Accepted |
| [0013](0013-coordinator-slot-format.md) | Coordinator slot-format epic — held-ID ranges (C1) + dynamic slots (C2) + Step-6 primary election (C3); supersedes the open decisions of `docs/dev/plan-step6-coord-primary.md` | Accepted |
