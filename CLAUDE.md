# combolite-core — project rules

> Inherits the master SSDLC ruleset (`~/.claude/CLAUDE.md`) automatically. This file adds
> combolite-core's stack modules, its **mandatory project tenets**, and its architecture.

## Project tenets — MANDATORY, ENFORCED (non-negotiable)

combolite-core is a clean-room C99, embeddable datastore for agentic AI. Three design pillars are
**paramount and mandatory** — every change is weighed against all three, and each is **enforced by a
gate, not left to memory** (per `@~/.claude/rules/topic-deterministic-gates.md`). A change that
regresses any pillar is not "done" and must not merge.

1. **Efficiency** — do the most with the least. No-heap-in-core, caller-owned buffers, bounded work,
   minimal footprint, lean dependencies (avoid external deps; never roll critical pieces — crypto =
   mbedtls, auth = app-side). Microcontroller-safe is a floor, not an aspiration.
   - *Enforced by:* no-heap-in-core check · dependency-minimalism gate (no new `third-party/` entry
     without a reviewed waiver, `@~/.claude/rules/std-supplychain.md`) · resource/leak discipline
     (`@~/.claude/rules/topic-resource-management.md`) · bounded-work review (no unbounded buffers,
     recursion, or allocations on untrusted input).
2. **Speed** — fast by design, async/parallel where possible. Set and hold **performance budgets**
   (latency p50/p95/p99, throughput) on critical paths; **no performance regression** merges; prefer
   the async + multithreaded serving path for concurrency (ADR-0010). Concurrency is first-class
   (Nth concurrent agents): lock-free read-mostly resolution, no global serialization where a
   fine-grained or optimistic design is possible.
   - *Enforced by:* performance-budget + no-regression gate on critical paths
     (`@~/.claude/rules/topic-performance.md`) · the async-in-serving-layer gate (ADR-0010) · the
     concurrency-correctness gates below (speed must never trade away correctness).
3. **Security** — fail-closed, verified, by default. Every untrusted boundary validated; fail closed
   on error/ambiguity; no rolled crypto (mbedtls) or auth (app-side/vetted); secrets never in code;
   adversarial-tested. Security gates are **merge-blocking**.
   - *Enforced by:* the SSDLC security battery — SAST/SCA/secret-scan, fail-closed error handling,
     `@~/.claude/rules/std-owasp-proactive.md` + `@~/.claude/rules/std-cwe.md` · fuzz/chaos on every
     parser and state-mutation (`@~/.claude/rules/topic-testing.md`, ASan+UBSan, TSan for threaded
     code) · no-hand-rolled-crypto/auth gate (ADR-0010).

**Triage note (codify over prose):** gates already in force — no-heap-in-core, ASan/UBSan, SAST/SCA/
secret-scan, the 100%-critical / ≥90% coverage floor, red→green bug-fix replay. **Owes-a-gate**
(standing backlog): a per-critical-path **performance-regression** gate (Speed) and the ADR-0010
async/dependency/TSan gates. Each is tracked as an issue and dogfooded in through the JEV drive.

## Applied rule modules
@~/.claude/rules/lang-cpp.md
@~/.claude/rules/std-owasp-proactive.md
@~/.claude/rules/std-cwe.md
@~/.claude/rules/std-supplychain.md
@~/.claude/rules/topic-cryptography.md
@~/.claude/rules/topic-concurrency.md
@~/.claude/rules/topic-resource-management.md
@~/.claude/rules/topic-performance.md
@~/.claude/rules/topic-numeric-correctness.md
@~/.claude/rules/topic-testing.md
@~/.claude/rules/topic-deterministic-gates.md
@~/.claude/rules/topic-documentation.md
@~/.claude/rules/workflow-cicd.md
@~/.claude/rules/workflow-release.md

## Architecture

- **Dual-build core (this repo, ADR-0012):** C99, white-box, caller-owned buffers, single-writer baton +
  lock-free read-mostly resolution, multi-session commit via the write-set ring + coordinator
  (ADR-0004/0008). Two profiles behind `CDB_CONCURRENT`: **OFF (default) = embeddable** — no-heap-in-core,
  bounded, microcontroller-safe (the Efficiency floor, gate-enforced); **ON = concurrent** — MAY use
  heap/threads in-core (parallel readers, background jobs; single-writer now, MVCC multi-writer
  adoptable). The "no malloc/threads in core" gate runs on the embeddable (default) build.
- **Async serving layer (sibling module `combolite-serve`, ADR-0010):** thread-pool + non-blocking API +
  async I/O runtime; consumes the core by including its `src/` headers directly (ADR-0012, no facade);
  stdlib-only primitives.
- **Data model:** relational / document / vector / graph / time-series / blob. Index keys for every
  value type (ADR-0009: scalars, decimal, array/object, vector-equality, collated strings) except the
  opaque blob reference.

## Project-specific rules

- **Data classification:** stored content is confidential (may hold PII). At-rest encryption via mbedtls
  AEAD (domain/enclave model).
- Every design choice is open (greenfield); weigh each against the three tenets above and record
  non-trivial decisions as an ADR in `docs/adr/`.
- Dogfood all development through the JEV drive/gate (cpp C battery); keep the full suite green under
  the `core-cpu-debug` preset (ASan+UBSan).
