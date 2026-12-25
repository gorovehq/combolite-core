# 0037 — Deterministic design/spec gate: ADR structural lint (#161 slice 1)

- **Status:** Proposed (human review)
- **Date:** 2026-12-25
- **Spec:** n/a (process/tooling gate; no on-disk format change).
- **Builds on:** [0017](0017-f0-consumer-facade-skeleton.md) / [0018](0018-f1-facade-cmbql-query.md) (the facade gates already in `scripts/check.sh`), [0014](0014-jev-metrics-spine.md) (the JEV spine this repo is a metrics store for).
- **Issue:** combolite-core#161 (design/spec artifacts were not JEV-gated in-repo); tracks the remaining slices.

## Context

`scripts/check.sh` — the local-first aggregate gate — gated **code only**: the
Speed-tenet performance-regression gate and the two facade gates (ADR-0017/0018).
**Design artifacts (ADRs, the spec) had no in-repo gate** (#161). The standing
directive is to dogfood all design through the JEV stack; code was gated, design
was not, so a malformed or mis-numbered ADR — or a spec decision that contradicts
a hard constraint — could land on nothing but human review.

`@~/.claude/rules/topic-deterministic-gates.md` says: prefer the deterministic
lever; reach for a calibrated judge only for the residue determinism cannot settle.
The design corpus has a deterministic, high-value core worth gating first:

- the ADR corpus uses **three** title styles (`# N. …`, `# NNNN — …`,
  `# ADR-NNNN: …`), but every ADR carries a number that must match its filename, a
  Status, a Context, and a Decision;
- a mis-numbered, duplicate-numbered, or structurally-incomplete ADR is a
  deterministic defect (the duplicate-number problem has already bitten a sibling
  repo's ADR set).

The **semantic** question — does a decision stay consistent with the three tenets
and the cited prior sections? — is *not* deterministic; that is the Jev
calibrated-judge residue, which needs the external JEV drive / TypeSafe System One
and is out of scope here.

## Decision

Add **`tools/check_adr_structure.sh`** and wire it into `scripts/check.sh`
(fail-closed, after the facade gates). It checks every `docs/adr/NNNN-*.md`:

1. the number in the title matches the filename number, across all three title
   styles;
2. ADR numbers are unique (no two files share `NNNN`);
3. a Status, a Context, and a Decision(s) section are present.

These are the **format-agnostic common invariants** of the current corpus, so the
gate is green on today's ADR corpus and red on a mis-numbered / duplicate / incomplete
one. Number **gaps are allowed** (ADRs get superseded or skipped). The script ships
a `--self-test` that proves the checks go red on a synthetic bad ADR.

Scope boundary (what this gate does **not** do, tracked in #161):

- **Spec cross-reference integrity** (cited `§X.Y` exist; no dangling/withdrawn
  references; spec↔code citation integrity) — the next deterministic slice.
- **Jev calibrated judge** (decision ↔ hard-constraint consistency) — the residue;
  needs the external JEV drive. Until then, design stays gated by owner
  confirmation + the spec-first process, and the external drive attests/judges.

## Consequences

- ADRs are now **structurally gated locally**: a malformed, mis-numbered, or
  incomplete ADR fails `check.sh`. Chaos-validated — injecting a wrong title number
  into a real ADR makes the gate exit non-zero and name the file; `--self-test`
  proves the red path independently.
- This ADR, being well-formed, passes the gate it introduces (the gate that checks
  ADRs is dogfooded on its own ADR).
- `check.sh` stays the single local entry point; a new design gate is one more line
  there, fail-closed like the rest.
- The gap is **narrowed, not closed**: #161 stays open for the spec-cross-reference
  slice and the Jev-judge residue.
