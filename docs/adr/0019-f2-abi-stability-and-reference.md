# 19. F2 facade — public ABI stability gate, versioning tests, and API reference

Date: 2026-12-14

## Status

Proposed (human review)

Inherits ADR-0016/0017/0018's required human sign-off: the public consumer ABI is
a long-lived external contract, so each concrete slice lands only with human
review. F2 adds **no** public symbol — it hardens the frozen F0+F1 surface
(ABI 0.2.0) into a pinnable, versioned contract.

## Context

ADR-0016 decided a public, versioned, opaque **C ABI facade**
(`combolite/cdb_db.h`); ADR-0017 shipped F0 (open/close/txn + the dual-form
version), ADR-0018 shipped F1 (CMBQL query + typed streaming iteration, additive
ABI `0.1.0`→`0.2.0`). The surface is now *usable*, but nothing stopped a future
PR from silently breaking it — a renamed symbol, a changed signature, a
resized/reordered public struct, a renumbered enum — without a major bump.
External embedders (the Rust consumer, JEV memory) cannot safely **pin** a
surface that can drift unnoticed, and had no authoritative reference to embed
against.

F2 closes that with three deliverables over the frozen 0.2.0 surface, adding no
new public API and touching no engine/core/sibling code:

1. a deterministic, fail-closed **ABI-stability inventory gate**;
2. C **versioning + layout-lock tests**;
3. the hand-written **public API reference** plus a tested
   `open→query→iterate→close` example.

The authorizing request is issue **#122** (worktree `122-f2-abi-stability`), the
F2 slice of ADR-0016. Data classification: the inventory, version macros, and
reference are **public** by design (they are the surface consumers pin); F2
introduces no data path and the tested example uses synthetic data only.

## Decision

**1. ABI-stability inventory gate (`tools/check_abi_inventory.sh`).** A
compiler-free, deterministic awk/sed extractor produces a textual inventory of
the public surface — every exported function (normalized `ret name ( params )`),
the public enums/structs with **ordinal-tagged** members/fields (so order is part
of the record), the `CDB_ABI_VERSION_*` + combined macro + `CDB_QUERY_ERR_MSG_CAP`
— plus the two referenced contract enums it exposes by value, `cdb_status`
(`cdb_common.h`) and `cdb_value_type` (`cdb_value.h`), listed by name. The gate
runs two fail-closed oracles:

- **(A) freshness** — regenerate from the headers and require a byte-identical
  match to the committed `docs/abi/abi_inventory.txt` (no fuzzy matching; a stale
  inventory is RED);
- **(B) compatibility** — classify the committed inventory against the frozen
  `docs/abi/abi_baseline.txt` (`# baseline-version: 0.2.0`): a change with only
  **added** lines is additive and requires a **MINOR** bump; any **removed/changed**
  line is breaking and requires a **MAJOR** bump; identical is PASS. The
  version-component macros are excluded from the comparison set (they are the knob
  a change is classified *against*, not the surface).

It is wired into `scripts/check.sh` beside the opaque-boundary and no-engine-logic
gates, and mirrored/driven hermetically by `tests/test_abi_inventory.c`
(`CDB_ABI_ROOT` override on a temp copy). Deterministic-gate six-part mapping
(per `topic-deterministic-gates`): *invariant* = no breaking ABI change without a
MAJOR bump; *oracle* = regenerate+freshness-diff + baseline classification
(structural, not a gameable proxy); *trigger* = any PR (via `check.sh`);
*enforcement* = fail-closed, `set -euo pipefail`, skip/err = fail;
*chaos-validation* = `test_gate_red_on_unversioned_break` seeds a break and
asserts RED, additive+MINOR GREEN; *traceability* = committed inventory+baseline +
this ADR + CHANGELOG.

**2. Versioning + layout-lock tests (`tests/test_abi_version.c`).**
macro↔runtime consistency (`cdb_abi_version()` equals the `CDB_ABI_VERSION_*`
string; combined macro equals the derived integer), a **version lock** to 0.2.0
(so a bump is deliberate and forces this test + the baseline to move together),
and a **binary layout lock** — field-order via `offsetof` monotonicity (always),
plus exact `sizeof`/`offsetof` of the two caller-allocated public structs
(`cdb_conn_config`, `cdb_query_error`) on the LP64 ABI. Keeping the layout lock in
C (not the portable text gate) avoids compiler/padding variance in `check.sh`.

**3. Public API reference (`docs/api/consumer-facade.md`).** Hand-written: the
full F0+F1 surface, the embedding contract (opaque handles, caller-owned buffers,
borrowed views, additive-only-within-a-major, how to pin), and the quickstart
snippet mirroring the tested `tests/examples/facade_quickstart.c`.

**Inventory scope (bounded).** The authoritative surface is `cdb_db.h` plus the
two contract enums it exposes by value. `cdb_env` is referenced only by pointer
and is a separate, pre-existing public contract owned by its own module — it is
explicitly **out of this inventory's scope**, to keep the slice bounded.

## Alternatives

- **Inventory-diff gate vs a symbol-versioning linker script.** Rejected the
  linker approach (ELF version scripts / `.map` + `.symver`). It is toolchain- and
  platform-specific (ELF-only; brittle across the CPU/microcontroller targets),
  and a symbol map captures only *names*, not signatures, enum values, or struct
  field order — exactly the breaks we must catch. **Chosen the inventory diff:**
  portable (pure awk/sed, no linker/ELF dependency), human-reviewable, and
  signature/enum/field-order aware. The one thing text cannot pin portably —
  binary size/offset — is locked by the C layout test instead.
- **Hand-written reference vs a doc generator (Doxygen).** **Chosen hand-written**
  `docs/api/consumer-facade.md`. This is a **deliberate, recorded deviation from
  the master-§1 "configured generator" mandate**, justified: the public surface is
  one small header (<15 symbols) whose per-symbol docstrings already live in the
  header (the mandate's intent — current source docs — is met); a hand-written
  embedding-contract page (opacity rules, borrow lifetimes, how to pin) is clearer
  for an external embedder than generated per-symbol reference. Doxygen can be
  wired later without contradicting the gate; this ADR records the deviation so
  it is a choice, not an omission.
- **Lock the version in a test vs leave it floating.** **Chosen lock**
  (`test_version_locked_0_2_0`): the contract is explicit, so a version change is
  a deliberate act that updates the test and the baseline together. A floating
  version would let a bump (or a missing bump) pass silently.
- **Portable text gate + separate C layout-lock vs one combined compiled
  extractor.** **Chosen the split:** the `check.sh` gate stays compiler-free and
  portable (runs without a build) while binary layout is still pinned by a C test
  — each oracle clean and deterministic. A single compiled extractor would couple
  the gate to a build and reintroduce padding/ABI variance into the textual check.
- **Baseline co-edit risk.** A contributor could edit the header *and* regenerate
  the committed inventory in one PR to hide a break. Mitigation (not a gate):
  `abi_baseline.txt` is frozen, so any breaking change must *also* touch the
  baseline — a flagged, human ABI-review event — and the version-lock test forces
  a deliberate MAJOR bump. Reviewers focus on baseline/version diffs.

## Consequences

- **Positive.** Any unversioned breaking change to the public ABI is caught
  mechanically, fail-closed, before merge (red→green proven). External consumers
  get a pinnable, versioned contract and an authoritative, rot-proof reference.
  The gate is portable (no compiler/linker/platform coupling) and
  human-reviewable; the layout lock covers what text cannot.
- **Negative / costs.** A legitimate ABI change now carries a small ritual:
  regenerate the inventory, bump the version appropriately, and (for a breaking
  change) update the frozen baseline — each a reviewed, intentional step. The
  awk/sed extractor is bespoke parsing of a controlled header; it is bounded to
  the small public surface and covered by the hermetic `test_abi_inventory.c`, but
  a radical header-style change would need the extractor revisited. The Doxygen
  deviation means no generated HTML reference for this surface yet (accepted,
  recorded above).
- **Scope held.** No new public symbol; the embeddable core and siblings'
  direct-`src/` consumption are unchanged; the public header is byte-identical
  (zero inventory delta vs baseline). F0/F1 tests and the opaque-boundary +
  no-engine-logic gates stay green; the suite is clean under ASan+UBSan.
  F3 (a reference language binding) is **not** in this slice.
