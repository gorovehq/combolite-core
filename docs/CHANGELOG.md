# Changelog

All notable changes to `combolite-core` are documented here.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and the project aims to follow [Semantic Versioning](https://semver.org/spec/v2.0.0.html)
once it reaches its first tagged release. No version has been tagged yet, so all
entries live under `[Unreleased]`.

Issue and pull-request numbers refer to the `gorovehq/combolite-core` tracker.

## [Unreleased]

### Changed

- **Signature-algorithm agility — self-describing tagged on-disk signatures (ADR-0020, spec 12.5).**
  Persisted signatures (audit-chain events, signed revisions, signed document revisions) become a
  tagged blob `[sig_alg:1][body]` instead of a bare 64-byte ECDSA `r‖s`. `cdb_sig_alg` is a one-byte
  enum (`CDB_SIG_ALG_ECDSA_P256_SHA256 = 1`; 2+ reserved for a future hybrid classical+PQ scheme),
  `cdb_identity` carries a `sig_alg` field, and `cdb_sig_blob_size(alg)` sizes a trailer whose length
  is not stored. `cdb_identity_sign[_env]` now report the blob length (`out_sig_len`); `cdb_identity_verify`
  takes `(sig, sig_len)`, reads the tag, validates the body length, and **fails closed** on an unknown
  algorithm or a mismatched length. **Hard cutover (pre-1.0):** the tagged layout is canonical;
  validators reject the old bare-64 trailer. No stored format is migrated (no enclave/M27 store ships
  yet). Held to `tests/test_crypto_sig_agility.c` (round-trip, blob-size, unknown-tag, bad-length,
  unknown-identity-alg). Proposed — security-relevant format change pending human review.

### Security

- **Post-quantum posture (Phase 0) + strongest-by-default at-rest encryption (ADR-0020).** The
  symmetric at-rest layer (AES-256-GCM / ChaCha20-Poly1305 / AES Key Wrap / SHA-256) is already
  post-quantum-safe (Grover leaves AES-256 at 128-bit), so it needs no new primitive; the quantum gap
  is **signatures** (ECDSA P-256, broken by Shor), which the tagged format above makes migratable
  without a format break. When a master key is configured but no AEAD algorithm is selected, the
  database now defaults to **AES-256-GCM** rather than persisting plaintext (an explicit choice is
  never overridden; a keyless open stays plaintext). mbedTLS 3.6.5 ships no post-quantum primitive, so
  a hybrid ECDSA‖ML-DSA signature is **Phase 1**, gated on mbedTLS 4.x / TF-PSA-Crypto (or an approved
  liboqs) — tracked in `docs/BACKLOG.md`.

### Added

- **Content deduplication index (M26b port, ADR-0041).** `include/combolite/cdb_dedup.h`: find an
  entry by the hash of its content (optionally after whitespace normalization, whole or per
  paragraph), link duplicates to the canonical entry with the `$dedup` link type, and log and query
  telemetry events. `cdb_db_compact` now also removes index rows that no live link refers to. Public
  stores only; entries of an enclave store are refused with `CDB_E_SECURITY`.

- **Enclave directory records (M27 Slice A, `feat_m27-enclave-directory`).** An enclave is now a
  persistent catalog object (spec 14.3.4): `cdb_catalog_create_enclave` writes a kind-3 record into
  the public catalog body (key reference, current key version, rotation state, and the enclave root
  pages of field 19), assigning the enclave's ID from the **shared object counter** so stores and
  enclaves never collide, and `cdb_catalog_get_enclave` decodes it. `cdb_db_enclave_attach`
  is a low-level raw encryption-domain activation (no catalog record, no page allocation) for the
  pager/salt layer, which addresses domains directly below the enclave catalog.
- **Enclave root pages (M27 Slice B, `feat_m27-enclave-directory`).** Creating an enclave now writes
  its two **root pages** (page type `0x000A`, spec 14.3.5) — a 128-byte payload in the file's byte
  order (magic, format version, domain ID, commit sequence, and seven catalog roots, all 0 for the
  empty M27 enclave), encrypted under the enclave's page subkey and written alike to a primary and a
  mirror. `create_enclave` peeks the shared ID, opens the domain in memory so the pages encrypt, writes
  both, and names them in the directory record's field 19; the root pages and the record land in **one
  archive commit**, with the in-memory slot cleared on failure. `cdb_db_enclave_root_read` follows
  field 19 with a primary→mirror fall-back and validates the magic, format version and domain ID. The
  new multi-page write sequence is held to a dedicated create crash sweep (all-or-nothing recovery
  across every fault mode, REORDER included).

### Changed

- **`cdb_db_create_enclave` is now catalog-backed, assigns the ID, and takes a rotation policy (M27
  Slices A/C, breaking).** It no longer takes a caller-chosen `enclave_id`; the signature is
  `cdb_db_create_enclave(db, key_ref, rotate_interval, rotate_overdue, uint64_t *out_enclave_id)`. The
  call persists a directory record, allocates the enclave's ID from the shared counter, returns it, and
  opens the enclave in the session. `key_ref` is now **required** (the key must be resolvable on reopen,
  spec 12.3). `rotate_interval` (nanoseconds; 0 = the database configuration's default) and
  `rotate_overdue` (0 = the configuration's default, 1 warn, 2 refuse writes, 3 refuse open; spec
  12.4/14.3.4) set the enclave's rotation policy in the record; `rotate_overdue > 3` is
  `CDB_E_INVALID_ARG`. The CMBQL `CREATE ENCLAVE <id> KEY …` statement's `<id>` is currently ignored and
  the assigned ID returned (the CMBQL grammar now drops the operand — see below).
- **`cdb_db_open_enclave` opens from the directory record and drops `key_ref` (M27 Slice C, breaking).**
  The signature is now `cdb_db_open_enclave(db, enclave_id)`: the directory record is the source of
  truth, so the caller supplies only the ID. Open resolves the record's **stored** current-version key
  reference (never a caller-supplied one), opens the domain, and **authenticates** the derived key by
  reading a root page — a key that does not authenticate it is the wrong key, so the open fails
  `CDB_E_SECURITY` and caches nothing (spec 14.3.5). `CDB_E_NOT_FOUND` for an ID that is not an enclave
  or names a dropped one. The low-level, catalog-free raw-domain path stays `cdb_db_enclave_attach(db,
  domain_id, key_ref)`; callers that opened a raw attach-domain by a second handle now use it. The CMBQL
  `OPEN ENCLAVE <id> KEY …` statement's `KEY` clause is now ignored (the record's reference is resolved);
  the grammar drops the operand — see below.
- **CMBQL enclave grammar drops the vestigial operands (M27 F-C1c, breaking syntax).** The strict
  compiler now parses one operand per enclave statement, matching the C API: `CREATE ENCLAVE KEY
  <key>` and `create_enclave(<key>)` (the ID is assigned from the shared counter), and `OPEN ENCLAVE
  <id>` and `open_enclave(<id>)` (the key is resolved from the directory record). The old
  two-operand forms (`CREATE ENCLAVE <id> KEY …`, `OPEN ENCLAVE <id> KEY …`, `create_enclave(id,
  key)`, `open_enclave(id, key)`) are **rejected** — verified by `test_compile_reject` (the strict
  grammar boundary). `ROTATE ENCLAVE <id> KEY <uri>` is unchanged (rotation names its new key).
- **Per-enclave rotation enforcement at open (M27, spec 12.4/14.3.4).** `cdb_db_open_enclave` now
  refuses to open an enclave whose key rotation is **overdue** and whose overdue response is
  `3` (refuse-open): it returns `CDB_E_SECURITY` **before any key is fetched** (the rotation state is
  public). Overdue is computed from the record's timer — `now - rotate_last > interval`, with the
  interval defaulting to the database configuration (`rotation_interval_days`, days→ns, overflow-guarded)
  and the overdue response defaulting to the database rotation policy. The clock is the coordinator's
  monotonic-backed clock, so a backward wall-clock jump cannot flap the decision. Refuse-**writes** (`2`)
  is not yet enforced: an enclave has no data-store write path at this milestone, so that guard is
  deferred to the enclave-store slice (tracked) rather than shipped unprovable.

### Removed

- **Generated (reference-less) enclave keys.** `cdb_db_create_enclave` no longer accepts a NULL
  `key_ref` to mint a random in-memory-only key: a persistent enclave's key must be resolvable on
  reopen (spec 12.3). Pager/salt-layer code that wants an ephemeral raw domain uses
  `cdb_db_enclave_attach` with an explicit reference.

### Security

- **Enclave key wrapping moved to deterministic AES Key Wrap (M27 prerequisite, `fix_crypto-aes-kw-wrap`).**
  `cdb_crypto_wrap_key` now wraps the 32-byte enclave/domain key under the master key with **AES Key
  Wrap** (NIST SP 800-38F "KW", RFC 3394) via mbedTLS `nist_kw`, replacing the random-nonce AES-256-GCM
  envelope. The wrap is **nonce-free and deterministic**, so the CWE-323 nonce-reuse class is now
  structurally impossible (there is no nonce to reuse — the earlier fixed-nonce bug was
  GHSA-2xx7-85rc-w3q8). `CDB_WRAPPED_KEY_SIZE` changes from 60 (nonce ∥ tag ∥ ciphertext) to **40**
  (wrapped material ∥ 8-byte ICV); safe because no wrapped key is persisted before M27. Unwrap verifies
  the ICV and fails closed (no key bytes emitted) on mismatch. Held to an **RFC 3394 §4.6 known-answer
  test** and a determinism test, both proven red against the pre-change wrap. See ADR-0019. (M27)

### Removed

- **`cdb_crypto_wrap_key_env`** — AES Key Wrap is deterministic and consumes no RNG, so the
  environment-RNG wrap variant is gone; callers use `cdb_crypto_wrap_key` directly (ADR-0019).

### Added

- **Public consumer facade F1 — CMBQL query submission + streaming row iteration (ADR-0018, #122).**
  Additive over the F0 skeleton (ADR-0017): the opaque public ABI (`<combolite/cdb_db.h>`) gains an
  opaque `cdb_query` handle and `cdb_conn_query` (compile the CMBQL text against the connection's
  catalog — **compiled, never string-built**; a malformed query returns a typed, bounded
  `cdb_query_error` and never executes), `cdb_query_bind` (bind a public `cdb_value` as a **typed
  parameter**, never interpolated into text), `cdb_query_next` (caller-driven **streaming** — one row
  at a time, no full-result buffer), and `cdb_query_column` / `cdb_query_column_count` (typed public
  `cdb_value` columns). No internal engine row/cursor/compile/parameter type crosses the ABI;
  guarded double-close (no use-after-free); fail-closed DoS bounds on query text, wire, parameters,
  and concurrent queries. The facade stays a thin heap-backed pass-through driving
  `cdb_compile_query` + `cdb_exec_open`/`next`/`close` (core unmodified); the boundary gates are
  **strengthened** (a precise no-engine-logic allow-list + an extended opaque forbidden set) and
  chaos-validated (`CDB_FACADE_QUERY_CHAOS`, `CDB_FACADE_QUERY_OPEN_FAIL`). ABI bumped `0.1.0` →
  `0.2.0` (additive within major 0). Proposed — public ABI contract pending human review.

- **Metrics-spine M1a — the `cdb_metrics` Cost engine model (ADR-0014 / ADR-0015, #121).**
  A thin convention over the existing `cdb_ts` time-series engine + `cdb_decimal_agg` — **zero new
  on-disk / wire / CMBQL format** — records and reads the JEV metrics-spine **Cost** group. Series
  `g/cost/<metric>` (`tokens`, `usd`), tags `{run, repo, role}` (sorted), point payload
  `{phase, step, value:DECIMAL}` (phase/step are payload fields, not tags, so live series = runs ×
  metrics, not × phases × steps). `cdb_metrics_record_cost` + exact-decimal
  `cdb_metrics_cost_sum_by_phase` (`cdb_decimal_agg`, never float) + `cdb_metrics_cost_scan`
  drill-down; no-heap / caller-owned buffers, fail-closed. Tenant isolation is structural — the
  `cdb_ts` store is the tenant enclave, caller-supplied (never read from a tag/payload). Internal
  module (`src/cdb_metrics.h`); the serve ingest seam consumes it (combolite-serve M1b).

- **Coordinator Step-6 primary election — ADR-0013 slice C3 (#67); coordinator-slot-format epic COMPLETE.**
  A durable `coord/primary` record (magic `\x89CDBPRI\n`, epoch, primary slot, `nslots`, CRC32C@508;
  torn/missing → BUSY to the dead timeout, `nslots` < highest-slot+1 → CDB_E_CORRUPT, nonzero reserved →
  CDB_E_MALFORMED) plus lock-mode rank re-election in `beat_body` on the engine thread: rank-0 wins at
  once, otherwise a **non-blocking** next-try time (never sleeps in `beat_body`). A re-elected primary
  publishes the **in-memory** `nslots` (never a read-back, possibly-torn value), sets role 2, and keeps
  its clock; `hold_all` takes `coord/primary` and removes it at the last close; the fallback-mode elected
  primary writes it unlocked and a fallback joiner adopts a valid record's `nslots`. Tested with a
  three-process kill matrix (±baton, mid-rewrite), fail-closed decode, and a real-`flock` host-thread
  test. With C1+C2+C3 merged, the coordinator-slot-format epic (#67) is complete.

- **Dynamic coordinator slots — ADR-0013 slice C2 (#67).** The 64-slot compile-fixed coordinator
  (`CDB_COORD_MAX`) becomes dynamic up to `CDB_COORD_SLOTS_MAX` (65,534): per-slot state (peers, held
  ranges, slot bitmap) moves into a work block allocated once when the count is known. Work memory is
  caller-owned via new `cdb_db_config` fields `coord_work` / `coord_work_size` (appended) sized by
  `cdb_coord_work_size(nslots)`; the host env-allocs (or uses an embedded default buffer) when none is
  given, while an mcu / no-alloc build fails closed `CDB_E_OUT_OF_BUDGET` on a missing or too-small
  buffer. The scan keeps a bitmap and parses 1–5-digit slot names; loops run to the highest listed slot
  (`hi`) so no 0..65,534 open storm; `merge_journals` uses journal-only cursors. `max_coords` 0 = profile
  default (host 64, mcu 2). New accessors `cdb_coord_work_size` / `cdb_coord_peer_at` /
  `cdb_coord_primary_slot`. (Primary election — C3 — not yet wired.)

- **Coordinator held-ID ranges — ADR-0013 slice C1 (#67).** The coordinator slot record's fixed
  21-block held-entry-ID structure (21×1024 = 21,504-ID per-tx ceiling) is replaced by a bounded array
  of 14 `(store, start_id, count)` ranges in the 512-byte slot half, behind a `CDB_FEATURE_COORD_RANGES`
  incompat gate. Canonical form (ascending, non-overlapping, maximally coalesced, count≥1) is enforced on
  decode; claim coalesces adjacent runs, release splits ≤2; CRC32C@508 + double-half torn-write keep it
  crash-consistent and fail-closed (CDB_E_CORRUPT/MALFORMED). New bound: 14 non-adjacent spans × up to
  2⁶⁴−1 IDs each. (C2 dynamic slots + C3 election follow.)

- **Performance-regression gate — slice 2 (#113).** Extends the Speed-tenet work-metric gate to two
  more critical paths: the cdb_index B+tree range scan (`index_scan_nodes`, `index_scan_cmps`) and the
  cdb_pager commit path (`commit_node_flushes`, `commit_page_seals`) — eight deterministic work metrics
  over four paths now. Same discipline: counted work blocks, wall-clock advisory, `CDB_PERF_COUNTERS`
  OFF ships with zero overhead. Chaos lever proves red→green on each new path.

- **Speed-tenet performance-regression gate — slice 1 (#107).** Deterministic work-metric
  gate on the key-build/compare and pager-resolve hot paths. `CDB_PERF_COUNTERS` (OFF by
  default — zero added instructions in the shipped/embeddable build) instruments `cdb_key`
  and `cdb_pager`; `tests/bench_perf_gate` emits reproducible work counts from a fixed seeded
  workload; `scripts/perf_gate.sh` (run via `scripts/check.sh`) blocks on any regression vs
  `tests/perf/baseline.json`, fail-closed (errored/missing = fail); wall-clock is advisory
  only. A `CDB_PERF_CHAOS` lever proves red→green. A hosted CI job is authored but DISABLED
  under the active billing hold.

- **Dual-build concurrency flag — `CDB_CONCURRENT` (ADR-0012 slice DB1).** combolite-core
  can now be built in two profiles: **`CDB_CONCURRENT=OFF` (default)** is the
  **embeddable** core — byte-for-byte unchanged, no-heap-in-core, single-threaded,
  microcontroller-safe — and **`CDB_CONCURRENT=ON`** is the **concurrent** profile that
  (in later slices) MAY use heap/threads in-core (parallel readers / background jobs;
  single-writer now, MVCC multi-writer adoptable). DB1 adds only the CMake option + the
  `CDB_CONCURRENT=1` compile define + a host-only guard (`CDB_CONCURRENT=ON` requires
  `CDB_PROFILE=host`, since an `mcu` build is embeddable by definition); no in-core
  concurrency feature uses it yet, so both profiles build identical behavior and the full
  suite is green under each. The "no malloc/threads in core" gate runs on the embeddable
  (default) build. This supersedes ADR-0010's "core never links threads" boundary and the
  ADR-0011 facade — in-umbrella consumers (`combolite-serve`) link the concurrent profile
  and include the core's `src/` headers directly. Concurrency features land under the flag
  in slices DB2+.

- **String collation via application active keys — completes the index-key family
  (#65; ADR-0009 slice S4 of 4).** String keys were raw-UTF-8 byte order only.
  This adds the "active keys" mechanism (spec 6.2): a new value kind
  `CDB_TYPE_COLLATED_STRING` carries an application-supplied **collation sort key**
  (computed by the app's own ICU/CLDR) plus a human-readable **display** string.
  `cdb_key_collated` (new `CDB_KEY_RANK_COLLATED` 0x54) keys the sort-key bytes
  byte-wise, so the index orders by the app's collation — which can differ from,
  even invert, raw UTF-8 order (`"a" < "Z"` when the sort key says so) — while a
  read returns the display string. **Zero collation code / no ICU in the
  embeddable core** — the core only stores and `memcmp`-compares the sort key.
  Equal sort keys key identically (collation equivalence); the active key is
  required (fail-closed on a missing/over-long key, no partial key). Admitted in
  the table `indexable()` + `key_part()`; `BLOB_REF` stays the one non-indexable
  type; `cdb_key_compare`, the index node format and the B-tree are **unchanged**.
  Proof: `tests/test_key_collation_S4.c` — collation order follows the sort key and
  inverts raw UTF-8 (red→green), equal sort keys key identically, prefix/0x00
  self-delimiting, display round-trips, fail-closed. A built-in default collation
  (feature-flagged) is a deferred S5. **This completes ADR-0009** — every value
  type now has an index key except the opaque `BLOB_REF`.

- **Equality index key for VECTOR — vector columns are now indexable (#65;
  ADR-0009 slice S3 of 4).** A vector has no meaningful total order, so
  `cdb_key_vector` (new `CDB_KEY_RANK_VECTOR` 0x78) builds a canonical-bytes
  **equality** key — rank + element-type tag + dims (8-byte BE) + the canonical
  element data — for exact-match / uniqueness / dedup, with **no range or
  similarity semantics** (nearest-neighbour stays with the vector/ANN index).
  Equal vectors key byte-identical; a vector never collides with one of a
  different element type or dims that shares data bytes, because `(elem, dims)` is
  tagged into the key. A VECTOR also keys inside an ARRAY/OBJECT (composing with
  S2). Fail-closed (unknown element type, dims/data-length mismatch, over-long →
  `CDB_E_INVALID_ARG` / `CDB_E_BUFFER_TOO_SMALL`, overflow-guarded, no partial
  key). VECTOR admitted in the table `indexable()` + `key_part()`; **`BLOB_REF`
  remains the one non-indexable type**. `cdb_key_compare`, the index node format
  and the B-tree are **unchanged**. Proof: `tests/test_key_vector_S3.c` — equal
  vectors byte-identical, element change distinct, same-bytes different-type/dims
  distinct (red→green: dropping the `(elem,dims)` tag collides F32/I8), nested
  vector in an array, fail-closed. Collation (S4) completes ADR-0009.

- **Order-preserving index keys for ARRAY and OBJECT — composite columns are now
  indexable (#65; ADR-0009 slice S2 of 4).** `cdb_key_array` / `cdb_key_object`
  (new ranks `CDB_KEY_RANK_ARRAY` 0x68, `CDB_KEY_RANK_OBJECT` 0x70) build
  lexicographic, **self-delimiting** keys: a composite is a rank byte, then each
  element / `(field, value)` pair emitted as its own rank-tagged sub-key, then a
  `0x00` end marker. Since `0x00` sorts below every rank byte, the marker is a
  universal terminator — a prefix array/object sorts before any composite that
  extends it, and element boundaries are unambiguous (`[[1],2]` and `[[1,2]]`
  never collide). **Object keys are canonical by the value format** (field IDs are
  stored strictly increasing), so two objects with the same contents key
  byte-identical. Bounded depth (`CDB_KEY_MAX_DEPTH` 16 → `CDB_E_DEPTH`),
  fail-closed on over-long (`CDB_E_BUFFER_TOO_SMALL`) or a non-indexable leaf (a
  VECTOR element, until S3 → `CDB_E_INVALID_ARG`), with **no partial key** left on
  failure. ARRAY/OBJECT admitted in the table `indexable()` + `key_part()`;
  `cdb_key_compare`, the index node format and the B-tree are **unchanged**. Proof:
  `tests/test_key_array_object_S2.c` — array/object order-preserving + prefix
  (red→green: dropping the end marker makes `[[1],2]`/`[[1,2]]` collide), nested
  ordering, byte-identical equal objects, mixed-type elements by rank, fail-closed
  (over-deep/over-long/VECTOR-leaf/wrong-type), compare-still-memcmp. VECTOR
  equality key (S3) and collation (S4) follow.

- **Order-preserving index key for DECIMAL — decimal columns are now indexable
  (#65; ADR-0009 slice S1 of 4).** A DECIMAL could not be indexed (`add_index`
  failed `CDB_E_INVALID_ARG`) because two decimals of different scale aren't
  comparable by their raw `scale + unscaled` bytes. `cdb_key_decimal` (new
  `CDB_KEY_RANK_DECIMAL`) encodes a **full arbitrary-precision, scale-normalised,
  order-preserving** key: sign class (negative < zero < positive), a scale-
  invariant biased adjusted exponent, then an order-preserving significand
  (most-significant digit first, trailing zeros stripped, terminated). Equal
  numeric values key to **byte-identical** bytes regardless of scale
  (`1.0 == 1.00 == 10e-1`); larger-magnitude negatives sort lower; the scheme is
  not limited to compact `|unscaled| < 10^38`. Fail-closed on a non-canonical
  input (`CDB_E_INVALID_ARG`) or a key that would exceed the buffer
  (`CDB_E_BUFFER_TOO_SMALL`, no partial key, sticky error). DECIMAL is admitted in
  the table's `indexable()` + `key_part()`; `cdb_key_compare`, the index node
  format and the B-tree are **unchanged** (the key is just more rank-tagged,
  memcmp-orderable bytes). Proof: `tests/test_key_decimal_S1.c` — order-preserving
  across sign/magnitude/precision (red→green), scale-normalised equality, negative
  ordering, arbitrary precision past 10^38, over-long/non-canonical fail-closed,
  compare-still-memcmp, and an end-to-end DECIMAL-column index range scan in
  decimal order. ARRAY/OBJECT keys (S2), VECTOR equality key (S3) and collation
  (S4) follow.

### Fixed

- **Opening a database while another process creates it (#183).** `cdb_db_open` now waits, up to 3 s,
  until the new archive's header is complete. Before, it could return `CDB_E_NOT_FOUND`, or commit to a
  header slot that the creator then overwrote, which left the database unopenable (`CDB_E_CORRUPT`).
- **CMBQL statements take long text (`fix_facade-long-statements`).** A string literal over 509 bytes,
  or a document body over about 490, made the statement fail while it ran, after the statements before
  it in the same call were written. A literal may now be as long as the statement limit allows, and a
  body up to 8 KiB; a literal that can't be stored is refused before anything runs. `cdb_proc_exec`
  refuses a program whose stated length is not the bytes supplied. New:
  `cdb_proc_vm_last_mutation_error`, `cdb_proc_vm_size`.
- **Widening an indexed column to DECIMAL is refused (fail-closed).** Making
  DECIMAL indexable (above) would otherwise have let an indexed `INT` column be
  widened to `DECIMAL` even though `INT` and `DECIMAL` index keys are encoded
  differently (`CDB_KEY_RANK_INT` 0x30 vs `CDB_KEY_RANK_DECIMAL` 0x34) — leaving
  the index with mixed-encoding, mis-ordered keys. `cdb_table_widen_column` now
  refuses it (`CDB_E_STATE`); a key-identical widen (`F32 → F64`) stays allowed.
  An index rebuild on widen is future work.

- **Per-store page sizes — a store selects a page-size zone at create (#65/#67;
  ADR-0008 slice C3 of 3, completing the zoned-file epic).** C1 landed zoned
  *resolution* and C2 the zone-aware *allocator*; both let a test target a zone
  directly. C3 closes the loop: **a store declares a page size at create**
  (`cdb_db_create_store_paged` / `cdb_catalog_create_store_paged`, recorded in the
  store's catalog `page_log2` — which create had previously hard-coded to the file
  default), and that store's page allocations are drawn **automatically** from the
  matching page-size zone. Zone selection is **share-by-size**: at most one zone
  per size class, shared by every store of that size (`cdb_pager_target_page_size`
  finds it, or creates it via the C2 zone-create path). The first non-default-size
  store **flips a uniform file to zoned** (zone 0 = the existing default region +
  the new size's zone, `CDB_FEATURE_PAGE_ZONES` set) — a one-way, terminal
  `UNIFORM → ZONED` transition, well-formedness-checked fail-closed. A file whose
  stores are all the default size stays `page_mode 0` (uniform), byte-for-byte
  unchanged. The document model is wired end-to-end (a doc store's revision pages
  land in its size's zone; the target is restored to zone 0 so anchor-map and pool
  index pages stay default-sized); other models keep the default this slice (the
  C3 remainder). Fail-closed: an out-of-range page size is rejected
  (`CDB_E_INVALID_ARG`), no store/zone created; selection/creation is a baton-held
  metadata op (`CDB_E_STATE` on a read-only/private pager); C1 resolution stays
  lock-free and C2 per-zone allocation independence holds. Proof:
  `tests/test_store_page_size_C3.c` (12 cases) — create records the size; a paged
  store's doc page lands in and resolves through its size's zone and round-trips
  across a reopen (red→green: forcing selection to zone 0 drops 7/12); two
  same-size stores share one zone; default-size file stays uniform; invalid size
  fail-closed; crash-consistent first-zone creation (faultenv-swept). This
  completes ADR-0008 (C1 resolution + C2 allocator + C3 per-store API).

- **Host environment: two threads could be given the same file slot (`fix_hostenv-file-slot-race`).**
  Slots are now claimed and released atomically.
- **Zone-aware, independence-preserving page allocation (#65/#67; ADR-0008 slice
  C2 of 3).** C1 landed zoned byte *resolution*; allocation was still global. A
  data page (or extent) is now drawn from **one page-size zone's own free space
  and frontier**, is labelled with that zone's size class, and is freed back to
  that zone (coalescing only within it) — so an allocation in zone A never scans,
  consumes, or coalesces zone B's free space. This **independence** (no shared hot
  free structure, no new lock — the single-writer-baton model, not lock-free
  multi-thread allocation) is what lets the allocator stay scalable as zones and
  stores grow, and keeps unrelated writers from false-conflicting on one global
  free list. The allocation target is a page-size zone (`cdb_pager_alloc_target`;
  C3 will set it from a store's page size); a full zone **grows fault-consistently**
  — it extends at the file frontier, or opens a new same-size zone, published after
  sync like the C1 zone table, so a crash mid-grow leaves no partial zone. A new
  per-zone free-space oracle (`cdb_pager_zone_free_pages`) reports a zone's free
  accounting for the independence proof. `page_mode 0` (uniform) allocation is
  byte-for-byte unchanged, and a non-zero target zone is rejected on a uniform file
  (`CDB_E_INVALID_ARG`); C1 resolution stays lock-free. An anchor leaf now records
  the **owning zone's** size class (not the file default) so the read-path
  size-class check agrees with the zone the page came from. Proof:
  `tests/test_zoned_alloc_C2.c` — zone-aware frontier placement + size class
  (red→green against a global allocator), round-trip in each zone, cross-zone
  independence via the oracle, per-zone reuse isolation, per-zone coalesce,
  fault-consistent grow, uniform unchanged, and target fail-closed. C3 (the
  per-store page-size create API) is the remaining slice.

- **Zoned-file byte resolution — the foundation for per-store / variable page sizes
  (#65/#67; ADR-0008 slice C1 of 3).** A file was addressed with one page size
  (`phys × page_size`). A file may now be **zoned**: partitioned into contiguous
  page-size zones described by a header-anchored, CRC-protected **zone table**
  (`CDB_REGION_FEATURE_PAGE_ZONES`, published after sync like the write-set ring). A
  physical page resolves to a byte offset through the table
  (`base_byte + (phys − first_phys) × page_size`), found by binary search —
  **lock-free and read-mostly** against a published immutable snapshot, so many
  concurrent agents resolve offsets without contending. `page_mode 0` (uniform) stays
  the O(1) `phys × page_size` fast path, byte-for-byte unchanged; the
  `CDB_FEATURE_PAGE_ZONES` **incompatible** flag gates a zoned file (old builds refuse
  it). Fail-closed: a torn/CRC-failing zone table, or a leaf `size_log2` that disagrees
  with its zone, fails the open (`CDB_E_CORRUPT`); bounded page sizes and zone counts
  keep every resolve multiply inside `uint64_t`. Proof:
  `tests/test_zoned_resolution_C1.c` — uniform unchanged, two-zone resolution + page
  round-trip, torn-table fail-closed, header-derivable zone 0, leaf/zone mismatch,
  feature-flag gating, overflow bound, bounded entry count, and a concurrent-resolution
  smoke. red→green on the zoned math; full `ctest` green under `core-cpu-debug`
  (ASan + UBSan). (The per-zone allocator and the per-store page-size API are slices C2
  and C3.)

- **Lost commits, and databases that could not be opened again, when processes open, close and merge at
  the same time (`fix_coord-lost-commits`).** A dead slot is merged under its lock; a live journal is
  read from one open file; only the last process to close removes its journal; recovery keeps joiners
  out; a lock on a removed file is never accepted; a process alone checks its commits against journals
  left behind (spec 5.9.4, 5.9.5, 14.4.7).
- **Large values can be stored in contiguous multi-page extents (#65/#67; ADR-0007
  slice B).** An overflow / large value was stored as a chain of single pages, each
  carrying a next-page pointer. The pager now grants a contiguous run of pages
  (`cdb_pager_alloc_extent`) and the overflow path stores a large value as one
  multi-page **extent** — sealed and verified as a single `extent_len × page_size`
  unit, with fewer allocations and no per-page chain overhead. The
  `CDB_FEATURE_MULTIPAGE_EXTENT` **incompatible** feature flag is set on a file the
  first time it allocates an extent, so a build that doesn't understand extents
  refuses the file; a file that never allocates one stays readable by old builds.
  **Fail-closed:** a torn or corrupt extent (fewer than `extent_len` pages durable,
  or a failing CRC/AEAD over the span) is rejected (`CDB_E_CORRUPT` /
  `CDB_E_SECURITY`), never partially returned; with no contiguous run available the
  value falls back to the single-page chain. Old single-page-chain values read
  unchanged. Proof: `tests/test_overflow_extent_B.c` — contiguous alloc + split,
  whole-run free/coalesce, bound rejection, extent store + round-trip, single-unit
  seal/open, **torn-extent fail-closed**, old-chain back-compat, no-space fallback,
  feature-flag gating, and the single-page path unchanged. red→green on the extent
  store; full `ctest` green under `core-cpu-debug` (ASan + UBSan). (Extents are
  scoped to the overflow/large-value path; general-page and variable-page-size work
  remain per ADR-0007.)

- **Journal record bodies are now optionally compressed (#75, slice 1 of 2; spec
  §15.3).** The `cdb_codec` (LZMA2) compression already wired for column chunks and
  document bodies (#56 FR2) now also applies to journal record payloads. On append
  a payload is compressed when compression is enabled (`doc_compress`), the codec
  is available, and the result actually shrinks it; the record is marked
  `CDB_RECORD_FLAG_BODY_CODEC` and read decompresses it. **Compress-then-encrypt**:
  a payload is compressed before AEAD encryption, so encrypted journals still
  shrink and ciphertext is never fed to the codec. **Fail-open**: with no codec,
  no env allocator, an incompressible payload, or compression off, the payload is
  stored raw (flag clear) exactly as before — never larger than plaintext. A record
  that claims compression but fails to decompress fails closed (`CDB_E_CORRUPT`);
  old unflagged records read unchanged. `tests/test_journal_compress_75.c` proves
  stored-smaller + round-trip, compress-then-encrypt round-trip with tamper failing
  closed, incompressible/tiny raw fallback, unflagged back-compat, and the
  no-codec/no-env fall-open path. red→green on the compression; full `ctest` green
  under `core-cpu-debug` (ASan + UBSan). **Page-body (pager) compression is
  deferred to slice 2.**

### Fixed

- **Savepoint rollback no longer silently keeps non-journaled state changes — it
  now fails closed (#67; #42 FR4.2).** `cdb_tx_rollback_to` undoes journaled data
  records after a savepoint mark, but non-journaled changes written straight
  through after the mark (time-series retention, enclave create/open, master /
  enclave key rotation, RBAC register-principal / grant-role, trigger register /
  unregister) could not be undone — so a rollback that spanned one *succeeded* yet
  left it applied, an incorrect rollback. A per-transaction crossing counter
  (`tx_nonjournaled_count`, snapshotted into each `cdb_tx_mark`) now records such
  changes; a rollback to a mark crossed by one returns `CDB_E_STATE` and changes
  nothing, rather than silently half-rolling-back. A rollback not crossed by a
  non-journaled change, and a change made *before* the mark, behave exactly as
  before. (Truly reversing those changes remains future work; this closes the
  silent-incorrect-rollback hole fail-closed.) Proof:
  `tests/test_savepoint_nonjournaled_67.c` — crossed→refused, data-only→succeeds,
  pre-mark→no-block, per-op-site increments only on success in a tx, read-only /
  out-of-tx don't increment, sequential savepoints detect crossings independently,
  refusal idempotent, and stale/null/malformed marks rejected. red→green on the
  refusal; full `ctest` green under `core-cpu-debug` (ASan + UBSan).

- **Table creation is now a single atomic catalog commit — no more `version == 0`
  droppable remnant after a crash (#65; #40 FR5).** Creating a relational table was
  several catalog commits (the store record, then its column IDs, settings, and
  schema version); a crash between them left a store whose settings never landed,
  which read back with `version == 0` and had to be dropped/reclaimed. A catalog
  **batch** (`cdb_catalog_batch_begin` / `batch_commit`) now stages every mutation
  of the create and makes them durable in one commit (scoped to the table-create
  path only; other catalog callers are unchanged). A crash before that commit
  leaves no store at all — the name is free, a retry succeeds, and reclaim frees 0
  pages; a crash after it leaves a fully usable table. Proof:
  `tests/test_table_atomic_create_65.c` runs a deterministic faultenv device-crash
  sweep over the create and asserts every interrupted create leaves no remnant and
  a completed one is usable; red→green against per-op commits; full `ctest` green
  under `core-cpu-debug` (ASan + UBSan).

- **Five more unguarded `(float)` narrowing casts in `src/cdb_math.c` hardened
  against silent overflow (#81, same class as #79/#80; CWE-197/-681).** A computed
  `double` narrowed to `float`, written to `*out`, and returned `CDB_OK` without an
  `isfinite` guard shipped `Inf`/`NaN` behind the success code. `cdb_math_vec_dot`,
  `cdb_math_vec_distance`, `cdb_math_mat_det` (2×2 and 3×3), and `cdb_math_mat_trace`
  now cast to a local, return `CDB_E_OVERFLOW` on a non-finite result, and write
  `*out` only on success (mirrors #80). Finite results are unchanged. Surfaced by a
  static narrowing-cast audit (same class as #79/#80). Proof:
  `tests/test_math_overflow.c` — one overflow regression per site (`CDB_E_OVERFLOW`,
  `*out` untouched) plus a finite-unchanged case; red→green against the pre-guard
  code; full `ctest` green under `core-cpu-debug` (ASan + UBSan).

- **Disjoint-writer false collisions eliminated: the reconciled-write-set ring is
  wired into the live commit path (#60 B1) — `#33` DATA-LOSS-CRITICAL gate
  narrowed, not relaxed (`src/cdb_db.c`, `src/cdb_pager.c`/`.h`,
  `tests/test_coord_writeset_ring_e2e_f60.c`, ADR-0004).** `coordinate_commit`
  rejected every commit whose archive `committed_seq` had advanced past the
  transaction's base, **regardless of write-set overlap**, so a peer's frequent
  reconcile made **disjoint** writers that merely straddle it false-collide
  (≈3–6 % of commits). The reconciled-write-set ring (module + format + unit
  tests, #60 B1 / PR#70) is now **populated and consulted** on the live path:
  - **Populate** (`merge_journals`, inside the existing `cdb_pager_commit`):
    each folded transaction's write-set keys (data `(store, entry)` keys and
    unique-index key-hash keys) are collected from `apply_range`'s record walk
    and appended to the header-anchored ring, tagged with the new
    `committed_seq`. The ring is one pinned archive page of the ring's own
    CRC-protected bytes, published by the same pager commit that raises
    `committed_seq` (**publish-after-sync**), so a peer never sees a
    `committed_seq` whose covering ring entry is not yet durable. A fresh ring
    primes its `floor_seq` to inception so it never claims coverage of reconciles
    that predate it (retrofit-safe).
  - **Consult** (`coordinate_commit`): when the sequence advanced, the committer
    reads the ring from the archive snapshot it sees
    (`cdb_pager_read_wsring_region`, PART 0) and calls
    `cdb_wsring_straddle_disjoint`; it **allows** only a straddle the ring
    provably covers **and** that is disjoint from every reconciled key in the
    range, otherwise rejects.
  - **Fail-closed (non-negotiable, #33).** Any absent/torn/old/corrupt or
    half-published region, incomplete coverage, accumulator or own-key overflow,
    or read error leaves the decision `0` → `CDB_E_COLLISION` — exactly today's
    conservative reject, so the wiring is **provably no-worse-than-current**. A
    reconciled-away overlap (the #33 cardinal case) is still rejected; the #33
    open-path genuine-loss guard and the #42 bounded wait are untouched.
  - **Scope.** Narrowing applies to the plain archive layout only; encrypted
    (AEAD) and tamper-evident (governance) archives take the conservative gate
    (absent ring) until the ring page is sealed like every other page.
  - **Proof.** `tests/test_coord_writeset_ring_e2e_f60.c` — a disjoint straddle
    now **SUCCEEDS** (red→green; the prior `CDB_E_COLLISION` assertion in
    `tests/test_coord_contention_collision_f60.c` is flipped to `CDB_OK`), while
    overlap, reconciled-overlap, and an unreadable region stay
    `CDB_E_COLLISION`; full `ctest` green under `core-cpu-debug` (ASan + UBSan).
- **Signed/attributed document revisions keep the original writer's principal
  across crash recovery (#65) — audit follow-up (`src/cdb_doc.c`,
  `src/cdb_journal.c`/`.h`, `src/cdb_db.c`/`.h`, `tests/`).** A document
  revision's delta carried no principal of its own, so when recovery re-applied
  it after a crash, `apply_change` (`src/cdb_doc.c`) attributed the revision to
  the **recovering** session's active identity (or `0`) rather than the original
  writer — silently corrupting the audit trail / non-repudiation for every
  revision recovered after a crash. The writer's `principal_id` is now **captured
  in the journal data record at write time** (`tx_put_in`, `src/cdb_db.c`) and
  **used on replay** so the recovered revision keeps its original attribution.
  - **Record format (versioned, backward-compatible).** A new record flag
    `CDB_RECORD_FLAG_PRINCIPAL` (`0x20`) marks a record that stores the 8-byte
    principal as a suffix of the record **body** — inside the region already
    covered by the trailer CRC (plaintext) or AEAD tag (encrypted), so the stored
    value inherits the record envelope's integrity. `cdb_journal_append_crypto`
    writes it (body grows by 8 when the flag is set); `cdb_journal_read_crypto`
    strips and validates it (length-checked, before the encrypted hidden-target
    varint decode). The flag *is* the version signal: a record written without it
    (an old journal, or a write under no active identity) decodes exactly as
    before. No header, epoch, or record-kind change.
  - **Fail-closed.** A record that claims `FLAG_PRINCIPAL` but whose body is too
    short to hold the 8-byte suffix is rejected `CDB_E_CORRUPT` (never an
    under-read). A record with **no** stored principal (`cdb_delta.has_principal`
    is the explicit tri-state, so a legitimately-attributed `0` stays distinct
    from "absent") falls back to today's documented behavior — the active identity
    or `0` — and never crashes.
  - **Live path unchanged.** On a normal commit the stored principal equals the
    active principal, so the non-recovery hot path attributes exactly as before
    (#40). Cross-identity **re-signing** of a recovered signed revision under the
    original key remains deferred (`docs/BACKLOG.md`): this change carries the
    principal and preserves the original stored envelope signature; it does not
    re-sign under the recovering session.
  - Held to `tests/test_doc_principal_sig_f40.c`: `test_recovery_replay_keeps_original_principal`
    (red→green — write under A, recover under B, recovered principal is A not
    B/0), `test_old_format_record_falls_back` (no stored principal → non-crashing
    fallback), `test_record_principal_roundtrip_versioned` (new- and old-format
    records decode; principal round-trips), and `test_principal_short_body_rejected`
    (DoS edge → `CDB_E_CORRUPT`). The existing #40 roundtrip/no-identity/
    mismatched-signature tests, the #37/#54 audit suites, and the #33 guard stay
    green. **Every other #65 item stays deferred** (see `docs/BACKLOG.md`).

### Added

- **M27 enclave key plumbing (#72 slice 1) — CR3 + CR2.** The in-core keystore
  now reads back a stored wrapped enclave key via a new unwrap caller
  (`db_enclave_unwrap_stored_key`, the counterpart to `cdb_crypto_wrap_key`),
  fail-closed `CDB_E_SECURITY` on a bad tag / wrong master with no key bytes
  written on the failure path (CR3); and the SEAL and REPL subkeys are now
  derived (HKDF) from the enclave key during key setup and held, wiped in
  `db_wipe_crypto` (CR2). **Deferred to later #72 slices:** CR5 (at-rest page
  encryption — wiring `domain_id` through every model's page-write path) and
  the consumer that actually encrypts CRDT replication slices with the REPL
  subkey. Tests: unwrap round-trip + tamper-fails-closed (`tests/test_crypto.c`)
  and the SEAL/REPL HKDF KAT (`tests/test_crypto_kat.c`).
- **General matrix determinant for dim ≥ 4 (#65) — audit follow-up, closing the
  #40 FR5 `cdb_math_mat_det` cap (`src/cdb_math.c`, `tests/`).** `cdb_math_mat_det`
  previously computed the determinant only for 1×1/2×2 (direct) and 3×3 (Rule of
  Sarrus), returning `CDB_E_UNSUPPORTED` for any dimension ≥ 4. It now computes
  the determinant for **dim 4 … `CDB_MATH_MAT_DET_MAX_DIM` (32)** via **LU
  decomposition with partial pivoting** — determinant = permutation sign × the
  product of the pivots, accumulated in `double` (matching `mat_mul`/`mat_vec_mul`).
  A **singular** matrix (a zero/near-zero pivot column) yields a determinant of
  exactly `0.0` with `CDB_OK` — a valid result, not an error. The elimination
  runs **in place on a bounded stack copy** (`double[32*32]`, 8 KiB), so the op
  stays **zero-heap**; the cap is checked **before any dim-derived sizing or
  indexing**, so an over-large `dim` can neither overflow the size computation
  (CWE-190) nor overrun the scratch (CWE-787) — above the cap (and `dim == 0`)
  returns `CDB_E_UNSUPPORTED` (documented cap). The dim 1/2/3 fast paths and the
  existing `float`/error-return conventions are unchanged. Held to a red→green
  regression (`tests/test_math_mat_det_general.c`: known 4×4 = 8, known 5×5 =
  −35, cleanly-singular ⇒ 0, 3×3 Sarrus continuity, above-cap ⇒ `CDB_E_UNSUPPORTED`,
  null ⇒ `CDB_E_INVALID_ARG`); `tests/test_math_mat_det_cap_f40.c` updated so the
  unsupported-boundary assertion moves from 4×4 to `MAX_DIM + 1`. **The remaining
  #65 items stay deferred-with-note** (recovery-replay signed principal, atomic
  table create, order-preserving keys, collation, document rollback-op, FTS
  modes, overflow re-sign, vector tuning — see `docs/BACKLOG.md`).
- **Time-series audit-completeness + retention-on-write (#63) — audit follow-up,
  deferred from #41 (`src/cdb_ts.c`, `tests/`).** Two focused time-series fixes,
  each at its real engine source site with a red→green regression test:
    - **Series-create audit event now always emitted (Item 1).** Creating a
      time-series series (`ts_series_in`) emitted no dedicated `CDB_AUDIT_SCHEMA`
      event, so the create was unaudited. A new `ts_schema_audit()` helper now
      records a redacted `CDB_AUDIT_SCHEMA` (store + new series id only), mirroring
      `db_governance_audit` and the `COLLISION` emit: it fires whenever the audit
      log is persistable (`has_catalog`), attributed to the active principal when
      one is registered and to **principal 0 (unattributed)** otherwise — never
      silently dropped when no identity is active (the same emit-unattributed fix
      as governance #37 and the single-writer path #54 F2; closes an OWASP A09
      audit-completeness gap). Best-effort: a failed audit append never fails or
      undoes the create. (`tests/test_ts_audit_unattributed_63.c`)
    - **Retention auto-enforced on write (Item 2).** Configured retention was
      applied only by an explicit `cdb_ts_apply_retention` maintenance call, so a
      caller that only wrote accumulated over-retention points indefinitely. The
      write path (`ts_append_in`) now applies the configured retention after
      journaling the points, using the trusted server clock (`cdb_db_now`,
      converted to the series' tick precision) — never a client-supplied point
      timestamp — so an over-retention series is trimmed on the next write with no
      explicit maintenance. The trim is **bounded** (removes only points older than
      `now − retention`, never in-window data) and **idempotent** (a no-stale write
      trims nothing), so it is safe to run on every append. Explicit
      `cdb_ts_apply_retention` behaviour is unchanged; it and the write path now
      share the lock-free inner helpers (`ts_get_retention_in` / `ts_drop_before_in`),
      removing a latent re-lock. (`tests/test_ts_retention_on_write_63.c`)
  - **Deferred (recorded, not started):** full **downsample-on-write** (Item 2 ships
    retention-trim-on-write only), **compaction modes**, **predicate pushdown**, and
    **retention-in-transaction** remain follow-ups — see `docs/BACKLOG.md` (→ #63).

- **Blob-store extras (#56) — audit follow-up to #39
  (`src/cdb_blob.{c,h}`, `src/cdb_doc.{c,h}`, `src/cdb_proc.{c,h}`,
  `src/cdb_compiler.c`, `src/cdb_db.h`).** Three declared-but-unwired blob-store
  capabilities are closed at their real engine/compiler source sites, each with a
  red→green regression test:
  - **External-file attachments (FR1, `cdb_blob.c`).** `cdb_blob_store_external_db`
    / `cdb_blob_read_external_db` store and read a blob body in an external
    companion file (the `cdb_blob_ref` flags bit 0 that previously had no code
    path), routed entirely through `cdb_env` file ops — no hardcoded POSIX. The
    file is content-addressed (name from the SHA-256 / enclave HMAC-SHA-256 of the
    body). Reads **fail closed**, returning no bytes, when the external file is
    missing (`CDB_E_NOT_FOUND`), a different size than `ref->total_len`
    (`CDB_E_CORRUPT`, catches truncation/growth), or — by default — does not hash
    to `ref->hash` (`CDB_E_CORRUPT`), reusing #39 verify-on-read for the external
    bytes. Test: `test_blob_external`.
  - **Doc-body compression (FR2, `cdb_doc.c`).** The document write path now
    compresses a body through `cdb_codec` (LZMA2, spec 15.2/15.3) when the new
    opt-in `cdb_db_config.doc_compress` is set, keeping the compressed form only
    when it saves at least 1/8 and **falling back to stored-raw** otherwise; reads
    transparently decompress into a bounded buffer (decompression-bomb guarded).
    A compressible body is stored compressed and reads back byte-identical; an
    incompressible one is stored raw and also reads back identical. Default off,
    so existing callers are unaffected. Test: `test_doc_compress`. **Scope:**
    doc-bodies only — **journal and page compression are deferred** (see
    `docs/BACKLOG.md`), not half-wired.
  - **CMBQL blob create + read opcode (FR3, `cdb_proc.c` + `cdb_compiler.c`).**
    New ISA opcodes `CDB_MUT_BLOB_CREATE` / `CDB_MUT_BLOB_READ` and CMBQL grammar
    forms `create_blob(store, content)` / `read_blob(store, ref)` (and
    `CREATE BLOB … CONTENT …` / `READ BLOB … REF …`), wired to the real
    `cdb_db_blob_*` engine (the query layer could previously only `free_blob`).
    Operands are validated and fail closed on malformed input; the read is a
    capped whole-blob-into-register (bounded resource use). Test:
    `test_proc_blob_opcode`.

### Fixed

- **Coordinator (#67) — measured per-op-kind completion estimate for the
  non-baton busy ops (`src/cdb_coord.c`, `tests/`), closing the #42 storage/coord
  follow-up (spec 5.9.6).** The five non-baton busy op kinds
  (`RECONCILE`/`COMPACT`/`GRAPH`/`RECOVER`/`REBASE`) previously always published
  the flat conservative constant (`CDB_COORD_ESTIMATE_CONSERVATIVE_MS`, 30 s)
  because the measured path in `estimate_of` was gated on holding the baton
  (`issued != 0`). The #42 bounded prepared-tx waiter (`cdb_db.c`
  `check_slot_collisions`, spec 5.9.5) therefore read a fictitious 30 s bound for
  an operation that may be finishing in milliseconds. A new `measured_estimate()`
  now derives the estimate from progress already in the coord record — **basis
  A/B:** the elapsed time since `status_start` scaled by work-left over work-done
  (`x`/`x_total`), the same formula the baton uses, but **without requiring the
  baton** for the five non-baton kinds; **basis C:** when no work counters are
  published, the bare elapsed time since `status_start`, **bounded below** the
  conservative constant. No new stored field: the one-field `cdb_coord.h` option
  was not needed.
  - **Finite + fail-closed (FR2/FR3, spec 5.9.6 security).** A non-baton busy op
    with no measured basis still falls back to the conservative constant (never
    `UNKNOWN`); `COMMIT` without baton progress and unknown op kinds stay
    `UNKNOWN`; idle is 0. All basis math guards divide-by-zero, `x_total < x`,
    and `now_us <= status_start`, and clamps below the `UNKNOWN` sentinel, so a
    corrupt/hostile peer record can at worst push the wait to the waiter's hard
    cap (`CDB_TX_WAIT_HARD_CAP_MS`), never beyond and never to `UNKNOWN`
    (CWE-190/-369 guarded).
  - **holder_outlasts semantics preserved (FR5).** A measurement is kept distinct
    from the constant fallback **by construction** — `measured_estimate` never
    returns exactly `CDB_COORD_ESTIMATE_CONSERVATIVE_MS` (a value landing there is
    nudged down 1 ms) — so `holder_outlasts`'s existing value test still treats a
    constant-fallback estimate as "says nothing" and only a genuine measurement
    may shorten the baton wait, with no stored flag.
  - Red→green regression test `tests/test_coord_measured_estimate_f67.c`
    (deterministic faultenv, virtual clock) proves measured ≠ constant & finite,
    no-basis → constant fallback, the fallback-magnitude collision nudge, and the
    #42 bounded wait still returning `CDB_E_BUSY` within bound against a measured
    non-baton holder — red on the merge-base (non-baton estimate was exactly
    30 000 ms), green under `core-cpu-debug` (ASan + UBSan). #42/#33 guards
    unchanged and green.

- **Executor (#52) — per-model live cursors / scan materialization
  (`src/cdb_exec.c`, `src/cdb_vec.{h,c}`, `src/cdb_link.{h,c}`).** The query
  executor's full-store scan is now complete and live-correct for the vector,
  time-series and link models (relational and document were already correct):
  - **VECTOR scan materializes `$vector`.** The `scan_read`/`scan_load` VECTOR
    path no longer force-zeros the record length after `cdb_vec_get`, so each row
    carries its encoded `$vector` value; large vectors flow through the existing
    host-profile grow path (`CDB_E_OUT_OF_BUDGET` bound preserved).
  - **TIME-SERIES and LINK scans emit real records**, not bare
    `store_id`/`entry_id` rows: the TS branch yields one record per live series
    (its key bytes) by **reusing the #41 `cdb_ts_list` enumeration** (no second
    enumerator added), and the LINK branch yields a serialized link record per
    **live** link via a new whole-store `cdb_link_scan`, which **reuses the
    #40/#60 `state_of()==LIVE` filter** so tombstoned/removed-end links are
    skipped.
  - **Correct live-entry count for an open store.** All three models now
    enumerate their committed **live** entries — vectors via the new
    `cdb_vec_next_live` over the entries index (delete removes from it), TS via
    `cdb_ts_list`, links via `cdb_link_scan` — instead of counting entry IDs up
    to the catalog's block-claimed `next_entry_id`, which lags an open store and
    over/under-counted it.
  - Fail-closed: any enumeration error propagates the model status and emits no
    row. The time-series/link cursor state lives in an arena allocation taken
    only for a live scan, so the other models' query memory budget is unchanged.
  - Red→green regression test `tests/test_exec_live_cursors_f52.c` drives the
    real executor scan site (missing-`$vector` / bare-ID / open-store miscount
    were red on the merge-base), green under `core-cpu-debug` (ASan + UBSan).

### Added

- **Coordinator (#60 B1) — reconciled-write-set ring (`src/cdb_wsring.{h,c}`,
  spec 14.22).** A bounded, append-only, format-versioned archive structure
  recording each reconciled transaction's write-set keys — `(store, entry)` data
  keys and unique-index key hashes — tagged with the `committed_seq` at which
  reconciliation folded them in. It is the archive-side signal that lets
  `coordinate_commit` narrow its blanket "`committed_seq` moved →
  `CDB_E_COLLISION`" gate: a committer whose **disjoint** write set merely
  *straddles* a peer reconcile can be allowed, while a writer whose write set was
  **reconciled away** (and so is no longer in any journal for
  `check_slot_collisions` to see) is still rejected — preserving
  first-committer-wins / no-silent-loss (#33). Every path is **fail-closed**:
  the gate admits only on a proven covered-and-disjoint decision; incomplete
  coverage (oldest-first eviction raising `floor_seq`, or batch overflow), an
  absent / old-format / torn / corrupt region (per-header and per-entry
  CRC-32C), a key-kind mismatch, or any intersecting key → `CDB_E_COLLISION`.
  Rooted by a reserved-region anchor (spec 14.1.6, feature index 1,
  `CDB_REGION_FEATURE_WRITESET_RING`) and published durably by the same pager
  commit that raises `committed_seq`; forward- and backward-compatible (a binary
  or archive predating the feature takes the conservative gate). The intersection
  + coverage logic is a pure function over a caller-provided byte region and is
  held to a committed deterministic red→green oracle
  (`tests/test_coord_writeset_ring_f60.c`): disjoint-allowed / overlap-rejected /
  reconciled-overlap-rejected / incomplete-coverage-rejected /
  torn-CRC-rejected / old-format-conservative, green under `core-cpu-debug`
  (ASan + UBSan). See ADR-0004. The #33 open-path guard
  (`test_multiwriter_open`) and the #42 bounded wait
  (`test_coord_bounded_wait_f42`) are unchanged and green. **This increment adds
  the ring module + format only; `coordinate_commit` and `merge_journals` are not
  yet wired to it, so the blanket gate is still live and #60 B1 stays open until
  the (verified, multi-process) live-path wiring lands — see ADR-0004 "Integration
  status".**

### Security

- **Query engine (DoS, CWE-674)** — bounded the recursive descents over
  **untrusted** precompiled query wire and stored-procedure bytecode
  (`cdb_query_skip_expr` / `cdb_query_skip_node`, and `build_exec_tree`) with an
  explicit recursion-depth cap (`CDB_QUERY_MAX_DEPTH`, 64 — the compiler's maximum
  emitted plan depth, peer of `CDB_VALUE_MAX_DEPTH=32`). Hostile deeply-nested
  wire reaching the public `cdb_exec_open` (directly or via `cdb_proc_exec`) now
  returns the typed error `CDB_E_DEPTH` instead of driving unbounded C recursion
  to a stack overflow (SIGSEGV) in the very code that gates untrusted input — the
  parser now fails **closed**. The depth counters are `size_t`, incremented only
  on the `depth < cap` branch, so they are bounded by the cap and cannot overflow
  (CWE-190). No behaviour change for valid, reasonably-nested wire; no public
  ABI/signature change. Held to a committed regression test
  (`tests/test_cdb_wire_depth.c`, red→green proven under ASan+UBSan).
  (Private security advisory GHSA-rf29-8939-p85v, finding F3)
- Bounded the LZMA2 decoder dictionary against the decompressed-output budget
  **before allocating**, closing a crafted-property-byte memory-exhaustion DoS
  in `cdb_codec_decompress`: a one-byte dictionary property (0..40) could map to
  a dictionary size up to ~4 GiB and drive an unbounded allocation through the
  host environment allocator. The decoder now rejects any dictionary larger than
  a valid stream of the stated output length requires (`CDB_E_CORRUPT`), with no
  change to valid in-budget decode. Held to a committed red→green regression
  test. (F4, GHSA-rf29-8939-p85v)
- Bumped the vendored Mbed TLS submodule from 3.6.2 to **3.6.5**, picking up the
  upstream maintenance and security fixes for the crypto primitives the engine
  relies on (AES-256-GCM, ChaCha20-Poly1305, SHA-256, HMAC, HKDF, ECDSA). (#1)
- **Key-wrap (nonce reuse, CWE-323)** — `cdb_crypto_wrap_key` / `cdb_crypto_unwrap_key`
  previously encrypted every wrapped enclave key under a **fixed** AES-256-GCM nonce, so a
  single master key reused the same `(key, nonce)` pair across wraps and key rotations —
  defeating GCM confidentiality and integrity. The wrap now draws a fresh random nonce per
  wrap and stores it with the ciphertext (`CDB_WRAPPED_KEY_SIZE` grew to nonce ∥ tag ∥
  ciphertext); unwrap reads it back. Held to a committed regression test.
  (GHSA-2xx7-85rc-w3q8)

### Fixed

- **Audit-trail residuals (#54 PART 1, deferred from #37) — three defined-but-unwired
  governance-evidence paths closed (`src/cdb_audit.{c,h}`, `src/cdb_db.{c,h}`; spec 12.5/12.7,
  OWASP A09). ADR-0005.** #37 wired KEY_OP/SCHEMA/BATON emit+sign and verify-on-read; these three
  fail-open gaps remained, each now wired at its real source site with a red→green test (red on the
  pre-fix tree, green after the source edit — anti-no-op, #40 FR1):
  - **F2 — `CDB_AUDIT_REVISION` (type 2) was never emitted.** A committed transaction that mutates a
    document or table store now emits **exactly one** REVISION event in `tx_commit_locked` (gated on
    a per-tx `tx_has_revision` flag set at the delta-stage site for `CDB_MODEL_DOCUMENT`/
    `CDB_MODEL_RELATIONAL` stores, reset in `tx_begin`). Reuses the #37 `db_governance_audit` guard
    shape: emitted when the audit log is persistable (`has_catalog`), attributed to the active
    principal **or principal 0** when none is registered (never gated on `has_identity` — that would
    re-open the #37 governance-no-principal hole); best-effort (a failed append never fails or undoes
    the commit); the recovery/replay apply path is deliberately **not** a site (would double-emit).
    `CDB_AUDIT_CUSTOM` (type 6) is confirmed **caller-driven** via the public
    `cdb_audit_log(CDB_AUDIT_CUSTOM, …)` application-governance hook — no silent dead type.
    (`tests/test_audit_revision_f2.c`.)
  - **F3 — BATON audited only on `cdb_db_reconcile`.** `db_reclaim_in` and `db_compact_in` also take
    the single-writer baton via `reconcile_hold`; they now emit a BATON event on the genuine
    not-held→held handoff (sampled before `reconcile_hold`, emitted on success), so a
    reclaim/store-move that seizes the baton is no longer unlogged. A standing-baton op does not
    double-emit. (`tests/test_audit_baton_f3.c`.)
  - **F4 — the chain append is now serialized under the coordinator baton.** `cdb_audit_log` brackets
    its `reload-head → build → index_put → update-head` sequence under the baton (take-if-not-held,
    append, release only what it took); on token denial it falls back to the existing reload-head
    floor (private-pager, best-effort) so it **never drops the event and never forks the shared
    chain**. Verify-on-read stays fail-closed (`CDB_E_SECURITY`), bound to the reader's active key
    (per-signer registry remains a follow-up). The deterministic oracle asserts the serialization
    *invariant* — a non-holder's append must acquire the exclusive baton — since a true simultaneous
    chain *corruption* is only an OS-thread race (non-deterministic); in the coordinator model every
    persistent append already holds the baton. (`tests/test_audit_serialize_f4.c`.)
  - **Out of scope (own effort):** M27 enclave crypto (CR5 enclave page encryption, CR2 SEAL/REPL
    subkey derivation, CR3 `unwrap_key` caller wiring) and the per-signer audit key registry — left
    untouched here, recorded in `docs/BACKLOG.md`.

- **CRDT replication convergence (silent divergence / data loss)** — multi-master
  replication merged deltas by **arrival order**, not causality, so two peers'
  concurrent writes to the same `(store, entry)` could converge to **different
  values depending on import order**, and the real merge primitives in
  `src/cdb_crdt.c` had **zero callers**. Convergence is now deterministic and
  import-order independent (spec 19.5/19.9):
  - **Real HLC on export** — `crdt_emit` carries the clock stamped at commit from
    the maintained `db->hlc` (each record in a transaction gets a distinct
    sub-tick), not the transaction counter / record sequence it faked before.
  - **Order-independent resolve** — import compares an incoming delta's HLC against
    the target record's stored convergence clock and dispatches by merge class:
    **LWW** (higher HLC wins, stable peer-id tiebreak), **PN-counter** (concurrent
    increments **net** — `+100@A` and `+50@B` converge to `150` either order,
    never last-write-wins, F1), **AWORSet** (link add-wins over a concurrent older
    remove), and **commutative time series** (duplicate points dedup). The merge
    class travels on the wire in the op byte's high nibble (the "merge nibble") and
    may be registered per store with `cdb_db_crdt_set_store_merge`.
  - **Both commit branches stamp** — the normal and the baton-expiry replay paths
    both advance the clock and stamp each record, so a multi-record transaction
    under replication never collapses to equal clocks and drops records on import
    (F2).
  - **Untrusted-delta validation** — imported deltas are validated fail-closed
    (`cdb_crdt_delta_validate`: known op/merge nibble, bounded length CWE-190,
    non-NULL non-empty payload); a malformed delta is rejected with no partial
    apply.
  - **Residuals** — the convergence state (per-record clock, per-peer PN state,
    per-store class) is a bounded in-core, **session-scoped** table like the
    existing `db->hlc` / version vector; record-level (not per-field) granularity;
    durable per-record persistence is deferred (value codecs
    `cdb_crdt_hlc_encode` / `cdb_crdt_pn_encode` provided for a backward-compatible
    side store). The on-disk format is unchanged, so old images open unaffected.
    **CD3** (vector-handshake codec wiring) and **CD4** (P2P gossip / discovery /
    sockets) remain deferred — they need a transport. Held to committed
    deterministic regression tests (`tests/test_crdt.c`:
    `test_convergence_order_independent`, `test_pn_counter_apply_nets`,
    `test_baton_expiry_multirecord_survives`, and per-type/validation tests,
    red→green under ASan+UBSan). (#38)
- **Time-series downsampling (silent wrong result over money, CWE-682)** — SUM,
  MIN, MAX and AVG over a `DECIMAL` field in a downsample recipe previously emitted
  **0 with no error** (the aggregation loop filled only the INT/F32/F64
  accumulators), silently corrupting money/exact data. They are now computed
  **exactly** using a bounded, allocation-free big-integer accumulator
  (`src/cdb_decimal_agg.{c,h}`): scale-aligned SUM, decimal-value MIN/MAX returning
  the exact stored winner, and AVG as `sum / count` at the bucket's maximum input
  scale rounded **half-to-even** (ADR-0003 — the spec left DECIMAL AVG rounding
  unspecified). A numeric aggregate over a non-aggregatable type now **fails closed**
  with `CDB_E_UNSUPPORTED` instead of a silent 0. No `double` round-trip, no
  `__int128`, C99, `no-heap-in-core` preserved; stored bytes are length-checked and
  intermediates fail closed with `CDB_E_OVERFLOW`. COUNT/FIRST/LAST and the
  INT/F32/F64 paths are unchanged. Held to a committed regression test
  (`tests/test_ts_downsample_decimal.c`, red→green proven under ASan+UBSan).
  (DECIMAL-downsample item of #40)
- Resolved three undefined-behaviour bugs caught by UndefinedBehaviorSanitizer,
  each held to a committed regression test (delivered together in #19):
  - **Crypto** — undefined behaviour on the cryptography path. (#15)
  - **Pager** — undefined behaviour in the pager. (#16)
  - **Index** — undefined behaviour in the ordered-index / B+tree path. (#17)
- Repository hygiene cleanups accompanying the UBSan fixes. (#19)

### Added

- **CMBQL-TEXT query-engine front-end** — the eight previously text-unreachable
  operators (`AGGREGATE`, `UNION`, `TRAVERSE`, `TEXT_SEARCH`, `VECTOR_SEARCH`,
  `HYBRID_RANK`, `ASOF_JOIN`, `UNNEST`) now have grammar/parser productions in
  `src/cdb_compiler.c` that compile from CMBQL text to the same CMBQ wire the
  executor consumes — reachable via the pipeline syntax (`… | text_search(…)`,
  `… | aggregate(by: […], n: count(*))`, `… | traverse(…)`, …) and the
  stream-operator constructors (`TextSearch`/`VectorSearch`/`Traverse`/
  `HybridRank`/`AsofJoin`/`Union`). `count(*)` and the aggregate functions parse
  inside `aggregate(…)` (closing the "Unknown function call" / "Unknown pipeline
  stage" backlog items); reserved words are accepted as field names. Malformed
  clauses fail closed with a typed parse error (CWE-20/-674). (#35)
- **Public `cdb_db_query(db, text, …)`** (`src/cdb_db.h`) — compiles CMBQL text
  against the database catalog and opens a streaming execution cursor, with
  caller-owned, no-heap-in-core buffers; fail-closed on parse/exec error. (#35)
- `docs/CHANGELOG.md` — this file. (#20)
- `docs/FAQ.md` — frequently asked questions covering what the engine is, the
  build/toolchain, the data models and CMBQL, cryptography, and coverage posture. (#20)

### Changed

- **Triggers now fire.** `cdb_trigger_dispatch` resolves a trigger's registered
  procedure (new `cdb_trigger_register_proc` / `cdb_db_register_proc` no-heap
  bytecode registry), marshals the mutated row's old/new values as procedure
  parameters, honours the per-trigger depth/cascade limit, and actually executes
  the procedure via the proc VM — fail-closed on a procedure error (it no longer
  `(void)`-discards its arguments and only bumps a counter). The commit path
  (`cdb_tx_commit`) captures matching-store mutations during a transaction and
  dispatches their post-commit triggers once the commit is durable
  (spec 11.6/11.9). (#35)
- Refreshed the `README.md` quickstart into a copy-pasteable
  clone → configure → build → test → coverage sequence against the real
  `CMakePresets.json` presets. (#20)

## Milestone history

The engine was built milestone by milestone (`docs/dev/milestones.md` is the
authoritative record). The arc below is reverse-chronological; statuses mirror
that file exactly — in-progress and planned work is **not** flattened to done.

- **M27–M32 — Enclaves, held logs, joined stores, principals & grants** — *planned.*
  Enclave directory and per-enclave catalogs, stores inside enclaves, the held
  log, joined stores and cross-domain links, moving stores between enclaves, and
  stored procedures / principals / roles / grants as catalog records. These build
  atop the now-corrected key-wrap primitive (per-wrap random nonce, GHSA-2xx7-85rc-w3q8),
  which is where wrapped enclave keys first persist to disk.
- **M26 — Enclave format foundation** — *in progress: format and salts done.*
  Store-ID slot on every page, hidden IDs on encrypted pages and delta records,
  HKDF subkeys with the Section 12.2 labels, and per-session salts (salt table,
  overlay nonce track, budgeted salt scrub). The demo database was rebuilt.
- **M25 — Compute acceleration (layers 1–4)** — *layers 1–4 done; approximate
  search's pending pass still runs on the CPU (BACKLOG).* Accelerator hook in
  `cdb_env`, mirrors, certified exact search, the fake accelerator (layer 1); the
  CUDA backend (layer 2); the Vulkan backend with checked-in SPIR-V (layer 3);
  bulk search and graph-refresh acceleration (layer 4).
- **M24 — Security & authenticated encryption** — *done.* AES-256-GCM and
  ChaCha20-Poly1305, envelope key wrapping, subkey derivation, key rotation,
  tamper-evident governance mode, identities and RBAC authorization.
- **M20–M23 — Parallelism and query** — *done.* Optional thread/mutex environment
  hooks and worker threads (M20); the CMBQL structured operator-tree core and the
  stored-procedure bytecode engine (M21); the human-readable CMBQL text language
  and its grammar/lexer compiling into that core (M22); cross-store atomic
  transactions, triggers, scheduled procedures, and procedure savepoints (M23).
- **M15–M19 — Models completed, transactions and the coordinator** — *done.*
  Links and the environment clock (M15); time series (M16); row-oriented tables
  and nibblets (M17); column-oriented tables and xz/LZMA2 compression (M18); the
  multi-process coordinator with primary/subordinate election, heartbeats, and
  recovery (M19).
- **M9–M14 — Documents, FTS, vectors, overflow** — *done.* Document revision
  chains and patches (M9); write-time document schema validation (M10); BM25
  full-text search (M11); vector collections with exact search (M12); the
  neighbour graph and approximate search (M13); overflow pages (M14).
- **M0–M8 — Foundations** — *done.* Build skeleton, warnings, sanitizers, test
  runner (M0); CRC-32C, varints, byte-order and value encoding (M1); the storage
  backend interface plus host-file and fault-injecting backends (M2); the file
  header (M3); pages, anchor map, and free-space list (M4); delta tracks,
  transactions, reconciliation and recovery (M5); space reuse and compaction (M6);
  the order-preserving B+tree index (M7); and the catalog (M8).

[Unreleased]: https://github.com/gorovehq/combolite-core
