# 12. Dual-build core (embeddable + concurrent) and direct src consumption

Date: 2026-12-01

## Status

Accepted. **Supersedes** the "core never links threads" boundary of
[ADR-0010](0010-async-multithreaded-serving-layer.md) and the opaque-facade consumption decision of
[ADR-0011](0011-opaque-public-facade.md).

**Owner decision (2026-12-01):** combolite-core becomes a **dual build** — the current embeddable,
no-heap, single-threaded, microcontroller-safe core as the **default profile**, plus a **concurrent
profile behind a feature flag** that MAY use threads and heap in-core. In-umbrella consumers
(`combolite-serve`, ADR-0010) consume the core by **including its `src/` headers directly**; the opaque
facade (ADR-0011) is **not built**. This is the stakeholder approval ADR-0010 reserved for core-level
concurrency.

## Context

ADR-0010 put all concurrency in a sibling serving layer and kept the core strictly embeddable (never
linked with threads), with core-level concurrency deferred and stakeholder-approval-gated. ADR-0011
then proposed an opaque public facade so heap-capable consumers could open sessions without touching
the core's white-box internals.

The owner has now **approved core-level concurrency as a build profile** and chosen **direct `src/`
consumption** over the facade. The core is a white-box by design (callers configure the pager and size
buffers), and the consumers are **in the same umbrella** (`db-combolite`), so including `src/` headers
is acceptable coupling and avoids building + maintaining a parallel facade API.

## Decision

### Dual build

A CMake feature flag selects the profile (building on the existing `CDB_PROFILE host|mcu` axis):

- **`CDB_CONCURRENT=OFF` (default) — the embeddable profile.** Byte-for-byte the current core:
  **no heap in core**, caller-owned buffers, single-writer baton, lock-free read-mostly resolution,
  microcontroller-safe. This profile is unchanged and remains the Efficiency floor.
- **`CDB_CONCURRENT=ON` — the concurrent profile.** The core MAY use **heap and threads** internally
  (e.g. parallel readers, background compaction/jobs). **Single-writer first; MVCC multi-writer stays
  adoptable** (ADR-0010). Concurrency features land incrementally under this flag.

Both profiles are first-class and kept green by a CI matrix. The embeddable guarantee is preserved as
the **default** and proven per-profile (see enforcement).

### Consumption

`combolite-serve` (and other in-umbrella components) **include combolite-core's `src/` headers
directly** (`cdb_db.h`, etc.) and link `libcombolite` — the concurrent profile for the serving layer.
No public facade is introduced; **ADR-0011 is superseded**. (If an *external*, out-of-umbrella embedder
ever appears, a clean public API — opaque facade or caller-sized in-place — can be revisited then.)

### Enforcement (JEV gates, revised from ADR-0010)

The ADR-0010 gate set stands, with gate 4 **re-scoped per profile**:

- **Gate 4 — "embeddable profile stays embeddable."** With `CDB_CONCURRENT=OFF`, the core sources have
  **no `malloc/free/calloc` and no threading/async headers** — enforced on the default/embeddable
  build so the microcontroller guarantee cannot regress. With `CDB_CONCURRENT=ON`, heap/threads are
  allowed in the core. The gate runs on the embeddable build; the CI matrix builds both.
- Gates 1 (no new external deps), 2 (no hand-rolled crypto/auth), 3 (stdlib-only threading), 5 (async
  in the serving layer), 6 (**TSan** data-race) are unchanged — and TSan now also covers the
  concurrent core profile, not only the serving layer.

### Serving layer

ADR-0010's serving layer (`combolite-serve`: worker pool, non-blocking API, async I/O) **remains** and
is still where the server-class surface lives; only its *consumption of the core* changes (direct
`src/` include) and the *hard "core never links threads" boundary* is relaxed to the dual build above.

## Tenets

- **Efficiency** — the embeddable (default) profile is unchanged and stays no-heap/microcontroller-safe;
  it is the Efficiency floor and the enforced default.
- **Speed** — the concurrent profile unlocks in-core parallelism (readers, background jobs) in addition
  to the serving layer, serving the Speed pillar.
- **Security** — both profiles pass the full security battery; TSan covers the concurrent core; no
  rolled crypto/auth; no new external dependency.

## Slices

- **DB1 — the dual-build flag.** Add `CDB_CONCURRENT` (OFF default) to CMake + the profile plumbing; the
  embeddable build is byte-for-byte unchanged; the concurrent build compiles (no features yet). Re-scope
  gate 4 to the embeddable build; add the CI matrix (both profiles) + TSan for concurrent.
- **DB2+ — in-core concurrency features** under the flag (parallel readers / background jobs), each
  TSan-proven; MVCC multi-writer deferred/adoptable.
- **combolite-serve** switches to direct `src/` consumption (its CLAUDE.md updated); drops the facade
  dependency.

## Consequences

- One codebase, two profiles: the embeddable guarantee is preserved as the default and machine-enforced;
  a concurrent profile is available where speed needs it. More build/test matrix (both profiles, + TSan).
- No facade to build/maintain; consumers couple to core `src/` (acceptable in-umbrella; revisit for an
  external embedder).
- ADR-0011's facade is superseded; ADR-0010's serving layer stands, its core boundary relaxed.

## References

- Supersedes ADR-0010 (core-boundary) + ADR-0011 (facade). `topic-deterministic-gates` (per-profile
  gate), `topic-testing` (TSan/chaos), `topic-concurrency`, `std-supplychain`. combolite-core `CLAUDE.md`
  tenets; combolite-serve `CLAUDE.md`.
