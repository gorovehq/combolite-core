# Speed-tenet performance-regression gate (#107)

combolite-core makes **Speed** a mandatory, gate-enforced tenet. This gate turns
that prose into teeth: a **deterministic work-metric** check that **blocks** any
change which increases the counted work of a covered hot path. It is the
`topic-deterministic-gates` pattern — an exact oracle, fail-closed, chaos-validated.

## Why work counts, not wall-clock

Wall-clock timing is machine- and CI-noisy, so it cannot gate deterministically
(a flaky gate is not a gate). Instead the bench counts **units of work** on a
**fixed, seeded, in-memory workload**. Those counts are exact and
machine-independent, so any increase beyond the tolerance band is a genuine
regression. The bench also reports wall-clock `ns/op`, but that is **advisory
only** — printed, never gated.

## Scope (slice 1)

Two hot paths are covered:

| Path | Metrics | Instrumented sites |
|------|---------|--------------------|
| `cdb_key` build + compare | `key_build_bytes`, `key_cmp_bytes` | `put_rank`, `put_escaped`, `cdb_key_compare` |
| `cdb_pager` logical→physical resolve | `pager_node_loads`, `pager_key_cmps` | `load_node`, `find_node` (via `find_node`/`get_node`/`leaf_for`/`entry_locate`) |

Index range-scan and the commit path are **slice 2** and are deliberately not
covered here.

## Zero overhead when shipped

The counters live behind the `CDB_PERF_COUNTERS` compile flag (OFF by default,
see the root `CMakeLists.txt` and `src/cdb_perf.h`). With the flag OFF the
`CDB_PERF_INC` macro expands to nothing and references none of its arguments, so
the shipped/embeddable build's hot paths are byte-identical to the
pre-instrumentation code — the Efficiency tenet is preserved. The flag is a
**measurement-only** switch; never enable it for a shipped build.

## Components

- `src/cdb_perf.h` — the `cdb_perf_counters` POD struct (plain `uint64`s, no heap)
  and the zero-overhead `CDB_PERF_INC` macro.
- `tests/bench_perf_gate.c` — the fixed seeded workload; emits machine-readable
  JSON work counts plus advisory `ns/op`.
- `tests/perf/baseline.json` — the committed baseline (per-metric `count` + `tol`).
- `tests/perf/compare.py` — defensive, fail-closed JSON comparator (stdlib only).
- `scripts/perf_gate.sh` — builds the bench with the flag ON, runs it, compares
  to the baseline, BLOCKS on regression.
- `scripts/check.sh` — the local-first aggregate gate; invokes `perf_gate.sh`.
- `tests/test_perf_counters.c`, `tests/test_perf_gate.sh` — the unit + shell tests.

## Running it locally

```bash
scripts/check.sh            # runs the gate (and future gates); BLOCKS on regression
scripts/perf_gate.sh        # just the perf gate
```

Exit codes: `0` GREEN (within band), `1` RED (regression — blocks), `2` FAIL
(fail-closed: missing/invalid bench or baseline, build error, or parse failure).
An errored or skipped gate counts as a FAIL, never a pass.

## Updating the baseline (human-reviewed)

A baseline change is only legitimate for an **intended** change in hot-path work
(e.g. a deliberate algorithm change). Regenerate it and **review the diff** before
committing:

```bash
scripts/perf_gate.sh --update-baseline
git diff tests/perf/baseline.json     # review: is this change intended?
```

Never regenerate the baseline just to make a red gate go green — that erases the
regression the gate exists to catch.

## Tolerance band

The slice-1 workload is fixed and fully deterministic, so the tolerance is **0**
(exact): any increase is a regression. The baseline schema carries a per-metric
`tol` slot for later slices whose paths have legitimate input-dependent variance.
To widen a single metric, set its `tol` (a fraction, e.g. `0.02` for +2 %) in
`tests/perf/baseline.json`; the allowed ceiling is `floor(count * (1 + tol))`.
Widen only with a documented reason — a loose band hides regressions.

## Chaos validation (red→green proof)

A guard never seen to go red is unproven. The build carries a chaos lever: with
`CDB_PERF_CHAOS` set, `put_escaped` does one redundant counted pass, inflating
`key_build_bytes` so the gate must go **RED**; without it, against the real
baseline, the gate is **GREEN**. The env read lives entirely inside the
`CDB_PERF_COUNTERS` block, so the lever cannot exist in the shipped (flag-OFF)
build. `tests/test_perf_gate.sh::test_chaos_lever_red_then_green` ships this proof.

## CI (currently disabled)

`.github/workflows/perf-regression-gate.yml` authors the hosted job
`perf-regression-gate` but leaves it **disabled** (`workflow_dispatch`-only plus a
job-level `if: ${{ false }}`) under the **active account-wide CI/CD billing hold**:
build and run the gate **locally** via `scripts/check.sh`. When the owner lifts
the hold **for this project, by name** (never bulk-enable), re-enable it by adding
the intended `on:` triggers and removing the `if: ${{ false }}` guard — see the
header of that workflow file — and make it a required status check so a regression
blocks merge.

## Slice 2 (#113) — index range scan + commit path

Slice 2 extends the gate to two more budgeted critical paths, for **eight** work metrics total:

| path | metrics |
|---|---|
| cdb_index B+tree range scan (seek + next) | `index_scan_nodes`, `index_scan_cmps` |
| cdb_pager commit (flush + seal) | `commit_node_flushes`, `commit_page_seals` |

The index counters are driven only by `cdb_index_seek` + `cdb_index_next` (a TU-local scan-active flag
gates the shared `descend()`/comparator, so `put`/`get`/`delete` leave them at zero). The commit
counters reuse the pager counter struct, isolated by `cdb_pager_perf_reset()` between the resolve and
commit bench workloads. `CDB_PERF_CHAOS` inflates one metric on each new path, so the gate's red→green
proof covers all four paths. The gate scripts and baseline mechanics are unchanged from slice 1.
