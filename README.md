# combolite-core

`combolite-core` is the embeddable, serverless multi-model database engine in C99. At rest, a database is a single archive file (`.cdbarch`). While open, a working directory (`.cdbwork`) manages lockfiles, write-ahead journals, slot coordinators, and transaction overlays.

The core engine is clean-room, strictly crash-safe, and designed with zero external dynamic dependencies. It natively stores five distinct data models within one engine:
- **Relational Tables**: Row-oriented with compound keys, secondary B-tree indexes, foreign keys, and catalog-driven schema migrations.
- **Document Pools**: Variable-length JSON documents with revision histories, delta patches, schema validation, and integrated full-text search (BM25 ranking).
- **Vector Collections**: Dense float32, int8, and 1-bit binary vectors with exact distance computation and an HNSW-like navigable small-world neighbour graph for sub-linear approximate nearest neighbour (ANN) search.
- **Graph Links**: Directed, weighted edges connecting entries across models with cardinality constraints, CASCADE / REFUSE / tombstone delete rules, and fast bidirectional edge lookups.
- **Time Series**: Append-only temporal metrics with bit-packed columnar blocks, millisecond/nanosecond timestamps, late-arrival policies, and downsampling rollups.
- **Content-Addressed Blobs**: Streaming zero-copy large object storage backed by incremental SHA-256 / HMAC-SHA-256 chunking across overflow page extents.

---

## Architectural Principles

1. **Zero Heap Allocation in Core**: The engine never invokes `malloc`, `realloc`, or `free`. All execution scratch space, page caches, and transaction buffers are supplied by the caller or through the host environment's optional allocator hooks (`cdb_env_ops`). This enables predictable memory boundaries and compilation for resource-constrained microcontrollers.
2. **Crash-Safe Journaling & Liveness Redesign**: All mutations are journaled with strict write-ahead ordering, CRC-32C checksums, and torn-write protection. Process liveness is strictly anchored to OS-level file locks on coordinator slot files; an ungraceful crash or process kill leaves the archive undamaged, allowing surviving or newly opened processes to safely reconcile or adopt pending journals.
3. **Canonical Binary Serialization**: Every multi-byte integer and float on disk is encoded through explicit endian-neutral macros (`cdb_endian.h`). Validators strictly enforce canonical forms and reject non-canonical encodings.
4. **Single-File Portability**: An idle database is entirely self-contained in a single archive file (`.cdbarch`), easily transferred, archived, or replicated.

---

## Prerequisites

- **C Compiler**: C99-compliant compiler (`gcc` >= 9 or `clang` >= 11).
- **Build System**: CMake >= 3.20.
- **Host OS**: Linux, macOS, FreeBSD, or POSIX-compliant environment.
- **Optional Accelerators**: NVIDIA CUDA Toolkit >= 11.8 or Vulkan SDK 1.3+ (handled via `combolite-accelerator`).

---

## Quickstart

This sequence takes you from a clean machine to a passing test suite using only the
CPU-only debug preset — no CUDA or Vulkan SDK required. It needs only the
[Prerequisites](#prerequisites) above (a C99 compiler and CMake >= 3.20).

```sh
# 1. Clone with the vendored submodules (Mbed TLS, xz, Unity).
git clone --recurse-submodules https://github.com/gorovehq/combolite-core.git
cd combolite-core

# If you already cloned without --recurse-submodules, fetch them now:
git submodule update --init --recursive

# 2. Configure the CPU-only Debug build (ASan + UBSan + the test suite).
cmake --preset core-cpu-debug

# 3. Build.
cmake --build --preset core-cpu-debug -j

# 4. Run the test suite.
ctest --preset core-cpu-debug --output-on-failure
```

Every preset name above is defined in [`CMakePresets.json`](CMakePresets.json).
`core-cpu-debug` is the toolchain-light default used throughout the docs; the
maintainers' long-term profile is `core-both-debug` ("the build to test in until
1.0"), which additionally requires the CUDA and Vulkan SDKs.

### Coverage build

Line and branch coverage are measured with Clang source-based instrumentation,
enabled by the `CDB_COVERAGE` option (off by default):

```sh
CC=clang cmake -S . -B build-cov -DCDB_BUILD_TESTS=ON -DCDB_COVERAGE=ON
cmake --build build-cov -j

cd build-cov
rm -rf prof && mkdir prof
LLVM_PROFILE_FILE="prof/%m-%p.profraw" ctest
llvm-profdata merge -sparse prof/*.profraw -o cov.profdata
```

See [`docs/dev/testing-and-coverage.md`](docs/dev/testing-and-coverage.md) for the
full `llvm-cov report` invocation and the coverage goals, and
[`docs/FAQ.md`](docs/FAQ.md) for the current coverage posture.

### Other presets

```sh
# CPU-only Release build (optimised, sanitizers off).
cmake --preset core-cpu-release
cmake --build --preset core-cpu-release -j

# Debug build with the CUDA + Vulkan accelerators (needs the CUDA and Vulkan SDKs).
cmake --preset core-both-debug
cmake --build --preset core-both-debug -j
ctest --preset core-both-debug --output-on-failure
```

See [`CHANGELOG.md`](docs/CHANGELOG.md) for release notes and the milestone history,
and [`FAQ.md`](docs/FAQ.md) for answers on the build, data models, CMBQL, and crypto.

---

## Getting Started: C99 API

All public database interfaces are declared in `<combolite/combolite.h>`.

> **Public consumer facade (ADR-0016 / ADR-0017 / ADR-0018 / ADR-0019, F0–F2).** External applications
> that embed combolite through a **stable, versioned** surface — rather than reaching into
> `src/` — use `<combolite/cdb_db.h>`: an opaque `cdb_conn` handle with `cdb_conn_open`/`close`,
> transactions (`cdb_conn_tx_begin`/`commit`/`abort`), and `CDB_ABI_VERSION` + the runtime
> `cdb_abi_version()` query. In-tree siblings keep direct-`src/` consumption (ADR-0012).
> **F1 (ADR-0018)** adds CMBQL **query submission + streaming row iteration** over the same
> opacity: `cdb_conn_query` compiles the query text (compiled, never string-built — a
> malformed query is rejected typed and never executes), `cdb_query_bind` binds typed
> parameters (user data as parameters, never interpolated into text), `cdb_query_next` streams
> one row at a time (no full-result buffer), and `cdb_query_column`/`cdb_query_column_count`
> expose typed, public `cdb_value` columns — no internal engine type crosses the ABI.
>
> ```c
> #include <combolite/cdb_db.h>
> /* ... cdb_conn *c opened via cdb_conn_open ... */
> cdb_query *q = NULL;
> cdb_query_error err;
> const char *sql = "SELECT title FROM Scan(\"books\") WHERE id == $0";
> if (cdb_conn_query(c, sql, strlen(sql), &q, &err) == CDB_OK) {
>     cdb_value id = {0};
>     id.type = CDB_TYPE_INT;  id.tag = CDB_TAG_INT;  id.as.i64 = 1342; /* bound, not interpolated */
>     cdb_query_bind(q, 0, NULL, 0, &id);
>     int has = 0;
>     while (cdb_query_next(q, &has) == CDB_OK && has) {
>         cdb_value_type kind;  const void *data;  size_t len;
>         if (cdb_query_column(q, 0, &kind, &data, &len) == CDB_OK && kind == CDB_TYPE_STRING)
>             fwrite(data, 1, len, stdout);  /* borrow valid until the next advance/close */
>     }
>     cdb_query_close(q);
> }
> ```
>
> F0 is the open/close/txn + versioning skeleton (ABI `0.1.0`); F1 is additive (ABI `0.2.0`).
>
> **F2 (ADR-0019)** hardens that surface into a **pinnable, versioned contract** (no new public
> symbol). The full reference — every function, struct, enum, the status/error surface, and the
> embedding contract (opaque handles, caller-owned buffers, additive-only within a major, **how to
> pin**) — lives in [`docs/api/consumer-facade.md`](docs/api/consumer-facade.md), with a tested
> `open→query→iterate→close` example. **Within major 0 the ABI changes only additively**: a
> deterministic, fail-closed stability gate (`tools/check_abi_inventory.sh`, in `scripts/check.sh`)
> diffs the committed inventory (`docs/abi/abi_inventory.txt`) against a frozen baseline and blocks
> any removed/renamed symbol, changed signature, reordered/resized struct, or renumbered enum
> without a **MAJOR** bump (additive needs a **MINOR** bump). **To pin:** gate on `CDB_ABI_VERSION`
> at compile time (e.g. `#if CDB_ABI_VERSION < 200`) and compare `cdb_abi_version()` at startup to
> catch a header/library skew.

### Minimal Lifecycle Example

```c
#include <stdio.h>
#include <string.h>
#include <combolite/combolite.h>

int main(void)
{
    cdb_status st;
    cdb_db_config cfg;
    cdb_db *db = NULL;

    /* Initialize default configuration */
    cdb_db_config_init(&cfg);
    cfg.page_size = CDB_PAGE_SIZE_4K;

    /* Open or create database archive */
    st = cdb_db_open("my_data.cdbarch", &cfg, &db);
    if (st != CDB_OK) {
        fprintf(stderr, "Failed to open database: %d\n", (int)st);
        return 1;
    }

    /* Begin a read-write transaction */
    cdb_tx *tx = NULL;
    st = cdb_tx_begin(db, CDB_TX_READ_WRITE, &tx);
    if (st == CDB_OK) {
        /* Define a relational table schema */
        cdb_table_def def;
        memset(&def, 0, sizeof(def));
        def.name = "users";
        def.name_len = 5;

        /* Create table in catalog */
        st = cdb_table_create(tx, &def);
        if (st == CDB_OK) {
            /* Commit transaction durably */
            st = cdb_tx_commit(tx);
        } else {
            cdb_tx_rollback(tx);
        }
    }

    /* Close database cleanly (flushes journals and removes coordinator slot) */
    cdb_db_close(db);
    return (st == CDB_OK) ? 0 : 1;
}
```

---

## Features as Built

- **M01–M09 Storage & Pager Foundations**: Variable-size B+Tree pages, leaf rebalancing, overflow chains, nibblet shared tail packing, CRC-32C validation, and dual-copy mirrored catalog headers.
- **M10–M14 Multi-Model Data Stores**:
  - Relational tables with primary keys, composite unique indexes, and column-level default values.
  - Document pools with JSON delta revisions, BM25 tokenizer and full-text index scoring.
  - Vector collections with cosine, Euclidean, and dot-product distances; f32, i8, and 1-bit Hamming binary vectors; incremental neighbour graph construction.
  - Time series blocks with run-length and bit-packed delta timestamps and values.
  - Graph links with token-based traversal and foreign key integrity cascades.
- **M15–M19 Transactions & Concurrency**:
  - ACID transactions with savepoint rollbacks (`cdb_tx_savepoint`, `cdb_tx_rollback_to`).
  - Liveness redesign (steps 1–5, 7): Multi-process coordination with POSIX slot locking (`lock_open`/`lock_close`), crash and kill sweeps (`test_coord`), journal adoption, and background responder threads off `mutex_trylock`.
- **M24 CRDT & Replication Core**:
  - Hybrid Logical Clocks (`cdb_hlc`) with causal total ordering.
  - Peer version vectors (`cdb_crdt_vector`) with dominance testing.
  - Field-level Last-Write-Wins (LWW) document registers, Add-Wins Observed-Remove Sets (AWORSet) for graph links, and PN-Counters.
  - Transport-agnostic binary delta-slice export/import (`cdb_db_crdt_export_slice`, `cdb_db_crdt_import_slice`).
- **M26 Partition Isolation & Encryption**:
  - Store ID slot headers on all pages.
  - Hidden IDs on encrypted delta journal records.
  - HKDF subkey derivation per store and tenant.
  - Session salts, salt tables, and memory scrub routines.
- **Hardware Acceleration Hook**:
  - Zero-overhead C dispatch hook (`cdb_env_ops.accel`) integrating optional CUDA and Vulkan hardware backends via `combolite-accelerator`.

---

## Known Issues

1. **Concurrent Database Creation**: If two processes simultaneously attempt to create a non-existent database file at the same instant without an external lock, an archive race can occur prior to slot initialization.
2. **Transaction ID Block Allocation Ceiling**: A single process is currently capped at 21 held ID blocks (21,504 new records) across open stores prior to transaction commit / catalog reconciliation (`CDB_E_OUT_OF_BUDGET`).
3. **Graph Refresh Walk Scalability**: For large vector collections (>15,000 vectors), CPU-bound reachability index walks in `check_entry` scale quadratically without hardware acceleration.

> The key-wrap nonce issue previously listed here is **resolved**: `cdb_crypto_wrap_key` now draws a fresh random AES-GCM nonce per wrap and stores it in the wrapped-key blob (`CDB_WRAPPED_KEY_SIZE` = nonce ∥ tag ∥ ciphertext), so one master key never reuses a `(key, nonce)` pair (advisory GHSA-2xx7-85rc-w3q8, CWE-323).

---

## ToDos

- Implement Step 6 dynamic coordinator primary election and dynamic slot count allocation (`coord/primary`).
- Finalize Enclave storage engines (M27–M31: enclave directory, stores, held logs, joined store cross-references).
- Implement catalog-level procedures, principals, and access grants (M32).
- Optimize graph refresh walks via batched index seeks.
- Add ARM64 NEON and CRC32 assembly optimizations to hardware acceleration path.
- Optional: evaluate deterministic AES Key Wrap (RFC 3394 / NIST SP 800-38F) for the key-wrap path as defence-in-depth before M27 persists wrapped keys on disk (the current random-nonce AES-GCM wrap is correct; this would remove reliance on nonce randomness entirely).

---

## Provisioned but Not Yet Implemented

The following features, interfaces, or operators are provisioned in headers, specification documents, or executor scaffolds, but are not yet fully implemented:

1. **Time-series rollup pushdown & a declarative-SQL aggregate path** (#35 follow-ups):
   The query **front-end** now reaches the full operator set from CMBQL text. The
   eight previously text-unreachable operators — `AGGREGATE`, `UNION`, `TRAVERSE`,
   `TEXT_SEARCH`, `VECTOR_SEARCH`, `HYBRID_RANK`, `ASOF_JOIN`, and `UNNEST` — have
   grammar/parser productions that compile to the same CMBQ wire the executor
   already consumes (`src/cdb_compiler.c`; spec 11.11). They are reachable through
   the **pipeline (Flux) syntax** — e.g.
   `Scan("notes") | text_search(query: "alpha", fields: ["body"])`,
   `Scan("telemetry") | aggregate(by: [device_id], avg_v: avg(voltage), n: count(*))`,
   `Scan("users") | traverse(link: "follows", dir: "fwd", min: 1, max: 3)` —
   and through the stream-operator constructors `TextSearch(...)`,
   `VectorSearch(...)`, `Traverse(...)`, `HybridRank(...)`, `AsofJoin(...)`,
   `Union(...)`. `count(*)` and the other aggregates (`sum`/`avg`/`min`/`max`/
   `first`/`last`/`stddev`/`variance`) now parse inside `aggregate(...)`, closing the
   prior "Unknown function call" / "Unknown pipeline stage" gaps; reserved words are
   accepted as field names in expression position. Malformed clauses fail closed
   with a typed parse error. **Triggers now fire:** `cdb_trigger_dispatch`
   resolves the registered procedure, marshals the mutated row's old/new values as
   parameters, honours the per-trigger depth/cascade limit, and executes it via the
   proc VM — fail-closed on a procedure error; the commit path captures matching
   store mutations and dispatches them after the commit is durable (spec 11.6/11.9).
   A public **`cdb_db_query(db, text, …)`** entry (`cdb_db.h`) compiles CMBQL text
   and runs it to a streaming cursor with caller-owned, no-heap buffers.
   *Still pending:* the declarative `SELECT … GROUP BY …` aggregate path (aggregates
   are reached via the pipeline/constructor syntax above, not yet inside a plain
   `SELECT` list), time-series rollup pushdown into chunk summaries, and
   full old/new **row-content** marshalling to triggers (dispatch currently
   marshals the mutated entry's identity).
2. **Coordinator Primary Election & Dynamic Slots (Step 6)**:
   - Dynamic allocation of coordinator slots beyond the compiled default and primary node designation via `coord/primary` (as outlined in `docs/dev/plan-step6-coord-primary.md`).
3. **Enclave Storage & Keystore (M27–M31)**:
   - Enclave directory and encrypted stores, held log compaction, cross-enclave moves, and joined store queries.
4. **Procedures, Principals, and Catalog Grants (M32)**:
   - Storing user procedures, cryptographic principals, and permission grants as catalog records.
5. **Automated Background P2P Replication Gossip (Spec 19 Draft)**:
   - While binary delta-state CRDT slice codecs and sync methods are implemented, automated background peer discovery and socket gossip are in draft specification.
6. **Prepared Transaction Estimate Wait (Spec 5.9.4/5.9.5)** — *implemented (#42)*:
   - The collision wait loop on prepared transactions now reads the holder's published completion estimate and waits at most `min(estimate + 2 s, 60 s)`, measured on the monotonic clock, then returns `CDB_E_BUSY` instead of stalling on an alive-but-slow holder; every busy op kind publishes a finite (conservative when unmeasured) estimate so the bound applies to all holders. See `docs/BACKLOG.md` (#42). *Still provisioned:* a per-op-kind measured estimate basis (device-class table, spec 5.9.6) to replace the shared conservative constant.
7. **Microcontroller Profiles (MCU Profile)**:
   - Microcontroller build target presets (`noxz`) are paused until post-1.0 release; the code preserves no-heap guarantees to ensure compatibility upon unpausing.

---

## Community & Contributing

- **Contributing:** see [`CONTRIBUTING.md`](CONTRIBUTING.md) (build, test, style, branch & PR
  workflow) — the authoritative ruleset is the umbrella `db-combolite/CLAUDE.md`.
- **Code of Conduct:** [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md).
- **Getting help:** [`SUPPORT.md`](SUPPORT.md), [`docs/FAQ.md`](docs/FAQ.md).
- **Architecture decisions:** [`docs/adr/`](docs/adr/).

## Security

To report a security vulnerability, please **do not** open a public issue. Use the private GitHub
Security Advisory flow (repository **Security** tab → **Report a vulnerability**). See
[`SECURITY.md`](SECURITY.md) for scope, response expectations, and the coordinated-disclosure process.

## Citing

If you use combolite-core in research or software, cite it via [`CITATION.cff`](CITATION.cff).

---

## License

MIT: See [`LICENSE`](LICENSE) for complete license text. Third-party components (Mbed TLS, xz, Unity)
are documented in [`ATTRIBUTIONS.md`](ATTRIBUTIONS.md).
