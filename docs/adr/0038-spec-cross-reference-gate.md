# 0038 — Deterministic design/spec gate: spec cross-reference integrity (#161 slice 2)

- **Status:** Proposed (human review)
- **Date:** 2026-12-25
- **Spec:** n/a (process/tooling gate; reads the spec + code, changes neither).
- **Builds on:** [0037](0037-deterministic-design-spec-gate.md) (slice 1: ADR structural gate in `scripts/check.sh`).
- **Issue:** combolite-core#161 slice 2 (the next deterministic slice named there).

## Context

Slice 1 (ADR-0037) gated ADR *structure*. The spec is cross-referenced two ways,
and neither was checked:

- **spec-internal:** prose cites other sections as **"Section N(.N)*"** (119 distinct
  references across `docs/spec/`);
- **spec↔code:** source comments cite the spec as **"spec N.N(.N)*"** (177 distinct
  citations across `src/` and `include/`).

A renumbered, deleted, or **withdrawn** section leaves these references dangling —
exactly the `14.21 withdrawn` situation #161 called out — and nothing caught it.
Both reference styles are consistent, high-volume anchors, so a dangling-reference
check is deterministic with no false-positive risk (an unknown number is flagged;
a valid one is not).

## Decision

Add **`tools/check_spec_xref.sh`** and wire it into `scripts/check.sh` after the
ADR gate (fail-closed). It builds the set of **real sections** — the top-level
numbers from the `docs/spec/NN-*.md` filenames plus every numbered heading in those
files (331 today) — and runs two checks:

- **A. spec references:** every `Section N(.N)*` in `docs/spec/` resolves to a real
  section;
- **B. code citations:** every `spec N.N(.N)*` in `src/` and `include/` resolves to
  a real section.

A dangling reference prints `file:line` and fails the build. The corpus is clean
today (0 dangling of either kind), so the gate is green now and red on the first
stale reference — e.g. a lingering `Section 14.21` or a citation to a renumbered
section. Ships `--self-test`; chaos-validated on the real corpus (a planted
`Section 99.99` and `spec 88.88` are both flagged with their location).

Scope boundaries (deliberate):

- **Coverage, not false positives:** bare `spec 17` code cites (no dot) and the
  second-and-later numbers of a plural list (`Sections 5 and 6`) are not matched.
  This under-reports; it never flags a valid reference.
- **Jev residue (#161):** whether a cited section actually *says* what the citing
  text claims is a calibrated-judge call, not structural — it needs the external
  JEV drive and stays out of scope.

## Consequences

- Spec and code cross-references are now **structurally gated locally**: renumber a
  section or withdraw one without fixing its references and `check.sh` goes red,
  naming each dangling `file:line`.
- Like the ADR gate, this is dogfooded — this ADR passes slice 1's ADR structural
  gate, and the two checks were proven red on the live spec + source before landing.
- `check.sh` now gates ADR structure **and** spec/code cross-references; the design
  half of the dogfood loop is deterministic where determinism reaches.
- #161 is **narrowed again, not closed**: the Jev calibrated-judge residue
  (consistency of a decision with the hard constraints and cited sections) remains,
  pending the external JEV drive.
