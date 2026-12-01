# 10. Async, multithreaded serving layer above the embeddable core

Date: 2026-12-01

## Status

Accepted (design pass; no code yet). Sets the concurrency direction for the project now that development is
greenfield: provide an async, multithreaded surface **where possible** without weakening the embeddable core
or taking on avoidable dependencies, and make the key invariants **enforceable by JEV gates**.

> **Amended by [ADR-0012](0012-dual-build-core-and-direct-consumption.md) (2026-12-01):** the hard "core
> never links threads" boundary is relaxed to a **dual build** — the embeddable profile (default) keeps
> this guarantee; a flagged concurrent profile MAY use threads/heap in-core. The serving layer and its
> gates below remain; gate 4 is re-scoped to the embeddable build, and consumers now include the core's
> `src/` headers directly (no facade).

**Owner decisions (2026-12-01):**
- **Home — a NEW sibling module/repo** (`combolite-serve`) that depends on `combolite-core`. The core stays
  embeddable, single-threaded, no-heap-in-core, and **never links threads/async**, so the microcontroller-safe
  guarantee is structurally protected. Making the **core itself** concurrent is left **open but gated on
  explicit stakeholder approval** — not designed out, not built here.
- **Write model — single-writer + many concurrent snapshot readers now; MVCC multi-writer kept adoptable**
  (the session/commit interfaces must not foreclose concurrent writers later).
- **Async shape — a non-blocking API + an I/O runtime**: the public serving API never blocks the caller's
  thread; a worker pool + async/non-blocking storage I/O (io_uring / epoll where available, a portable
  blocking-in-pool fallback) does the work behind it.
- **Primitives — stdlib only** (C11 `<threads.h>` / pthreads). Crypto stays **mbedtls** (vendored, not rolled);
  **auth stays app-side / vetted**. No new external dependency for concurrency.

## Context

`combolite-core` is a clean-room C99 datastore for agentic AI with a first-class target of many (Nth)
concurrent agents. Today it is an **embeddable library**: no heap in the core, caller-owned buffers, bounded
work, microcontroller-safe. Its concurrency model is a **single-writer baton** (one writer at a time) with
**lock-free, read-mostly** resolution (ADR-0008 C1); multiple sessions/processes coordinate commits through the
**write-set ring** (ADR-0004) and the coordinator. "Nth concurrent agents" is served today by **multiple
sessions against the shared file**, not in-process threads. C has no native async/await.

The new direction: run **async and multithreaded where possible**, **avoid external dependencies**, but **do not
roll our own critical pieces** (crypto, auth), and make this **enforceable via JEV rules**. The tension is real:
true multithreading + an async runtime conflict with the microcontroller-safe, no-heap core. The resolution is
to put concurrency **above** the core, not inside it.

## Decision

Introduce a **sibling serving module** (`combolite-serve`, its own repo/build, depending on `combolite-core`):

- **Worker pool (stdlib threads).** A bounded pool of C11/pthreads workers; each worker holds one core
  `cdb_db` session. The core is used exactly as today (synchronous, baton); the pool provides the parallelism.
- **Non-blocking API.** A handle/submission + completion API: callers submit an operation and get a completion
  (callback or poll), never blocking the calling thread. Blocking core calls run on pool workers.
- **I/O runtime.** An I/O-backend abstraction with an io_uring backend (Linux), an epoll + thread-offload
  backend, and a portable blocking-in-pool fallback — one interface, selected at build/run time. The embeddable
  core keeps its synchronous storage path untouched; the serving layer owns the async path.
- **Reader concurrency.** Lean on the core's lock-free read-mostly resolution + committed snapshots so N readers
  run truly in parallel; prove it under ThreadSanitizer.
- **Writer path.** Keep the **single-writer baton** via the coordinator / write-set ring now; writes from
  workers funnel to the baton. Design the session/commit interfaces so **MVCC multi-writer is a later drop-in**
  (versioned snapshots already exist) — adoptable without re-architecting the serving layer.
- **Primitives.** Thin, in-house pool / queue / latch on stdlib threads — non-security plumbing, no external
  dependency. **Crypto = mbedtls; auth = app-side.** Neither is rolled.
- **Core stays embeddable.** The core is not modified for concurrency; it never links threads. Core-level
  concurrency (parallel exec, background jobs, concurrent writers *inside* the core) is a documented, **deferred,
  stakeholder-approval-gated** option.

### Enforcement — JEV gates (fail-closed, per `topic-deterministic-gates`)

1. **No new external dependencies.** A gate diffs the vendored `third-party/` + build manifest against the
   approved set (mbedtls, unity, xz); any addition BLOCKS without a reviewed, time-boxed waiver. Deterministic.
2. **No hand-rolled crypto/auth.** A semgrep/pattern gate flags AES/SHA/HMAC/RNG or auth implementations outside
   the mbedtls boundary; a calibrated judge for the subtler cases. Fail-closed.
3. **Stdlib-only threading.** A gate rejects an `#include` of any non-stdlib concurrency/async library.
4. **Core stays embeddable.** A gate over the **core** sources: no `malloc`/`free`/`calloc`, no threading/async
   headers (`<threads.h>`, `<pthread.h>`, io_uring, …). Keeps the no-heap + single-threaded guarantee from
   regressing silently. (Extends the existing no-heap-in-core discipline.)
5. **Async in the serving layer.** A gate flags blocking syscalls (blocking `read`/`write`/`fsync`/`sleep`, a
   lock held across I/O) in the serving module; a judge-rule for subtler blocking. The public serving API must
   not block the caller's thread.
6. **Data-race proof.** **ThreadSanitizer** runs in CI on the serving/threaded code (ASan/UBSan already run), and
   every concurrency slice ships race + fault-injection tests (adversarial/chaos, `topic-testing`).

These become `jev-gate` provable rules **plus** CI + local `scripts/check.sh` gates, dogfooded through the drive
like every other rule.

## Slices (recursive, each gated + red→green tested)

- **SV1 — Serving skeleton + worker pool.** The sibling module, build, a stdlib worker pool, one core session per
  worker, a **synchronous pass-through** API over the core (parallelism, no async yet). Gates 1/3/4 land with it.
- **SV2 — Non-blocking API + completion queue.** Submit/complete handles; the public API stops blocking the
  caller. Gate 5 (async) + the bounded-queue backpressure.
- **SV3 — Async I/O backend.** The I/O-backend abstraction + io_uring/epoll backends + portable fallback.
- **SV4 — Concurrent-reader fan-out.** N parallel snapshot readers proven under **TSan** (gate 6); reader
  scaling benchmarks.
- **SV5 — The JEV enforcement gates** themselves (gates 1–6 as provable rules + CI/local), dogfooded.
- **Deferred:** MVCC **multi-writer** (SV6+, when adopted); **core-level concurrency** (stakeholder-gated).

## Consequences

- Concurrency lives where it belongs: the embeddable core's no-heap / bounded / single-threaded / microcontroller
  guarantees are **structurally protected** (the core never links threads), and a server-class profile gets true
  async + multithreading.
- No new external dependency is taken on; crypto/auth stay delegated to vetted code; the invariants are
  machine-enforced, not just documented.
- The serving module is a **new maintenance surface** (its own repo, CI with TSan, the I/O-backend matrix) and a
  new trust boundary (network/clients) that will need its own threat model (`workflow-threat-model`).
- Multi-writer and core-level concurrency remain open, deliberately deferred and gated — the design does not
  foreclose them.

## References

- ADR-0004 (write-set ring), ADR-0008 (zoned-file, lock-free resolution, concurrency-first). `topic-deterministic-
  gates` (codify prose → fail-closed gate), `topic-testing` (adversarial/chaos, TSan), `std-zero-trust` +
  `workflow-threat-model` (the new serving trust boundary), `std-supplychain` (dependency discipline),
  `topic-cryptography` (mbedtls, no rolled crypto), `topic-authn-authz` (auth app-side). The sibling serving repo
  will carry its own `CLAUDE.md` + ADRs and reference this one.
