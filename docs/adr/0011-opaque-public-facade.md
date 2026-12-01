# 11. Opaque public facade for consumers that can heap

Date: 2026-12-01

## Status

**Superseded by [ADR-0012](0012-dual-build-core-and-direct-consumption.md) (2026-12-01).** The owner
chose direct `src/` consumption + a dual-build core instead of a facade, so the facade is **not built**.
This record is kept for the decision history; the context below still describes why the core's session
API is internal.

Accepted (design pass). Unblocks the async serving layer (ADR-0010): it needs to open core sessions,
but the session API (`cdb_db_open`, `src/cdb_db.h`) is **internal and white-box** — the caller
configures the pager and sizes every buffer, and `cdb_db_config` + `struct cdb_db` embed nine internal
headers. Exposing that as the public API would leak the whole internal surface.

**Owner decision (2026-12-01):** add a **thin opaque facade** (not expose the white-box, not have the
sibling reach into `src/`).

## Context

combolite-core is a no-heap, caller-owned, microcontroller-safe embeddable core. `cdb_db_open` takes a
caller-allocated `cdb_db` plus a `cdb_db_config` the caller fills with its own buffers and a
`cdb_pager_config` — a deliberate white-box contract for embedded callers. `src/cdb_db.h` (908 lines,
the full `struct cdb_db`, 50 functions, includes 9 internal headers) is therefore internal.

Consumers that **can heap** — the async serving layer (`combolite-serve`, ADR-0010), apps, future
bindings — want a simple, encapsulated handle: open by path, operate, close, without knowing the pager
or sizing buffers. The embeddable white-box API must stay for embedded callers.

## Decision

Add a **heap-backed opaque facade** to combolite-core, as additive public API — the white-box core is
unchanged.

- **Public header `include/combolite/cdb.h`** declares an **opaque** `typedef struct cdb_db cdb_db;`
  (incomplete type; the full struct stays in `src/cdb_db.h`, private) and the facade functions. The
  header includes only public headers (`cdb_common.h`, `cdb_value.h`, `cdb_env.h`), never an internal
  one.
- **`cdb_open(const char *base, const cdb_open_options *opt, cdb_db **out)` / `cdb_close(cdb_db *db)`:**
  `cdb_open` heap-allocates the `cdb_db` and every buffer the white-box config needs (computing sizes
  from the open options via the existing `*_buffers_size()` helpers), fills `cdb_db_config` +
  `cdb_pager_config` internally, calls the white-box `cdb_db_open`, and returns the opaque handle.
  `cdb_close` tears down and frees everything. `cdb_open_options` is a SMALL public struct (path/create
  flags, page size, cache sizing, env override) — it exposes **no internal type**; zeros take sane
  defaults.
- **Operation subset grows as needed.** The facade starts MINIMAL (open/close + enough to prove a
  session: a store create + a document put/get) and grows per consumer need. Each added op takes the
  opaque `cdb_db *` and public value types only.
- **Internals stay private.** The 9 internal headers and the full struct are not promoted; the facade
  is the single public entry point for heap-capable consumers.
- **Embeddable path unchanged.** Embedded (no-heap) callers keep using the white-box `src` API directly.
  A caller-sized in-place variant (`cdb_db_sizeof`/`cdb_db_alignof` + init-in-place) is a possible
  future addition if a no-heap external consumer appears — deferred.

## Tenets

- **Efficiency:** the facade is the ONLY heap user, at the boundary; the core stays no-heap. One
  allocation path, freed deterministically on `cdb_close` (`topic-resource-management`).
- **Speed:** the facade is a thin pass-through — no copies, no extra indirection on the hot path.
- **Security:** `cdb_open` validates options fail-closed; `cdb_close` never leaves a partial handle; the
  opaque type prevents consumers depending on internals (stable ABI, smaller attack surface).

## Slices

- **FC1 — facade MVP:** `include/combolite/cdb.h` + `src/cdb_facade.c` with `cdb_open`/`cdb_close` + the
  minimal op set to open a session and round-trip one document; test (open/close, a put/get, fail-closed
  options, leak-clean under ASan). Unblocks `combolite-serve` SV1 (one core session per worker).
- **FC2+ — grow the op surface** as the serving layer and other consumers need (txn control, table/
  vector/ts/graph ops, query, cursors), opaque-handle + public-value-type only.

## Consequences

- The serving layer (and apps/bindings) consume the core through a stable, opaque, heap-backed API; the
  embeddable white-box core and its microcontroller guarantees are untouched.
- A new, small public surface to maintain + document — but far smaller and more stable than exposing the
  internal headers, and it keeps future core refactors free.
- `combolite-serve` SV1's per-worker core-session binding depends on FC1.

## References

- ADR-0010 (serving layer). `topic-resource-management` (deterministic teardown), `topic-api-design`
  (stable contract, opaque handle), `std-supplychain` (no new deps). The white-box `src/cdb_db.h`
  stays the embedded API.
