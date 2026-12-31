# 50. cdb_db_close joins the responder thread on every exit (#204 teardown SIGSEGV)

- **Status:** Proposed (human review)
- **Date:** 2026-12-31
- **Fixes:** db-combolite#204 (residual of #191; follows #192/ADR-0043). Unblocks the Larder Rust
  embedder (live write-path tests `#[ignore]`d on the ~3-7% teardown crash) and hardens
  combolite-serve (same `CDB_CONCURRENT=ON` profile).
- **Follows:** #191/#192 (ADR-0043 torn-`fd` publish), M20 (`674915d`, the responder thread +
  `stop_heartbeat_thread`).

## Context

#204 reported a residual intermittent **SIGSEGV at process teardown** (~2/30 serial, ~1/30
parallel) measured at `ddf254f`, under the concurrent profile after a process opens several
databases, writes, and closes them: the per-`cdb_db` responder (heartbeat) thread
(`heartbeat_worker`, `cdb_db.c`) was still alive at exit, faulting on coordinator/host-env state
being reclaimed, concurrent with another thread's `cdb_coord_join_work -> write_half -> pwrite`.
The issue asked for the responder to be **joined synchronously inside the close path**.

Root cause (not a missing join): `stop_heartbeat_thread` and its call in `cdb_db_close` have
existed since M20 — but the join sits **after** the coordinator reconciliation
(`cdb_db.c`, after `hold_all`/`reconcile_hold`). Three **error early-returns reached it first and
skipped it**:

- a failed in-transaction `cdb_tx_abort`,
- a failed `cdb_coord_hold_all`,
- a failed `reconcile_hold` (non-`BUSY`).

Each left `hb_running == 1` and the responder pthread (and the worker pool, destroyed at the same
later point) alive, outliving the `cdb_db`. These paths fire exactly under **concurrent multi-open
contention** (`hold_all`/reconcile returning transient errors), matching the measured few-percent
rate and the backtrace. So it was a close-path **completeness** bug, not a missing mechanism, and
not a missing `cdb_hostenv_fini`.

## Decision

Funnel the three error exits through a small idempotent helper `close_stop_threads(db)`
(`cdb_worker_pool_destroy` + `stop_heartbeat_thread`), called before each `return`, so **no exit
path of `cdb_db_close` leaves a background thread alive**. Both inner calls are idempotent (the
worker pool guards on `nthreads`, the responder on `hb_running`), so the normal teardown / the
`failed`-path `cleanup_concurrency` remain correct no-ops if already run.

The join is kept **where it is** on the success paths (after reconciliation) rather than hoisted
before `hold_all`: the responder must keep writing this coordinator's heartbeat while the main
thread holds coord locks during reconciliation, or peers could judge it dead mid-close (spec
5.9.6/5.9.8) and fence it — increasing the very `BUSY` failures. The fix only adds teardown to the
error exits, changing no coordinator/journal semantics.

Error exits still leave the db half-closed (coord held, handles/mutexes not reclaimed) — an
orthogonal pre-existing concern, out of #204 scope; closing the thread leak is strictly safer than
the prior behavior.

## Reproducer (deterministic red->green)

`tests/test_db_close_leak_204.c`: opens a real host environment (so the responder spawns), wraps
`open()` with a one-shot `CDB_E_IO` to force an error exit of `cdb_db_close` (the coordinator
hold/reconcile IO, before the teardown point), and asserts `db.hb_running == 0` after the failed
close. Proven **pre-fix FAIL** (`hb_running == 1` — "responder outlived a failed cdb_db_close")
→ **post-fix PASS**. Runs in the `core-cpu-debug` ASan+UBSan suite with leak detection off (the
half-closed db's orthogonal leaks); UAF/SEGV detection stays on, catching the actual teardown fault
pre-fix.

## Owed follow-up (#193)

The dedicated **`CDB_CONCURRENT=ON` + ThreadSanitizer** gate running a multi-open-then-exit
reproducer (the open follow-up to #192) is still unbuilt infra — there is no TSan/concurrent CMake
preset, and hosted CI is under the account-wide spend hold (build/run gates locally). This fix lands
with the deterministic ASan reproducer as the regression gate; wiring the TSan preset + gate stays
tracked as #193. The data race this fix removes (responder vs. teardown) is prevented by the join,
so the TSan gate is confirmation, not the fix.
