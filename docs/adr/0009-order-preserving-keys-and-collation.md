# 9. Order-preserving keys for composite types, and collation

Date: 2026-11-30

## Status

Accepted (design pass; no code yet). Plans the index key work deferred from #40/#42 (#65): an
order-preserving byte-key form for the types a B-tree cannot currently range over, plus locale-aware
string collation (spec 14.8.5) and application "active keys" (spec 6.2).

**Owner decisions (2026-11-30):**
- **DECIMAL** — FULL arbitrary-precision order-preserving encoding (not compact-only).
- **VECTOR** — EQUALITY key only: a canonical-bytes key for exact-match / unique / dedup, with no
  range semantics (range/similarity stays with the vector ANN index).
- **COLLATION** — BOTH: application **active keys** are the primary, always-available path now; a
  small **built-in default collation** behind a feature flag is an optional later sub-slice.

## Context

combolite is a clean-room C99 datastore for agentic AI. Its B-tree index (`cdb_index.c`) is keyed by
**order-preserving byte strings** built in `cdb_key.c`: a rank byte per value followed by a
memcmp-orderable encoding, so `cdb_key_compare` is a plain `memcmp` with length tie-break and the
index needs no type-aware comparator. Scalars are already covered — NULL, BOOL, INT (sign-flipped so
signed order becomes unsigned/memcmp order), F32/F64, TIMESTAMP, STRING (rank + escaped bytes),
BINARY, REF — and `cdb_table.c::indexable()` admits exactly those.

**The gap (deferred #40 FR5 / #42):** four value types have **no order-preserving key form**, so
`indexable()` returns 0 and `add_index` on such a column fails closed (`CDB_E_INVALID_ARG`) rather
than risk silent wrong ordering:

- **DECIMAL** — scale (varint) + unscaled integer (big-endian two's complement, canonical; compact
  mode requires `|unscaled| < 10^38`, `cdb_value.c`). Two decimals with different scales are not
  comparable by raw bytes; `1.0` (10e-1) and `1.00` (100e-2) must key equal and `2` must key above
  both. An order-preserving encoding must normalise across scale.
- **ARRAY / OBJECT** — composite values (ordered elements / field-value pairs). Orderable
  lexicographically, but only with a canonical element encoding and a delimiter/escape scheme so a
  shorter array sorts before its extension and element boundaries are unambiguous.
- **VECTOR** — element type (f32/f16/bf16/i8/bit…) + dims + packed data (`cdb_value.c`). A vector has
  **no meaningful total order** — a range B-tree over vectors is semantically wrong. The useful index
  operations are exact-match, uniqueness, and nearest-neighbour (the last already served by the
  dedicated vector/ANN index).

Separately, **STRING keys are raw UTF-8 byte order only** — correct and stable, but not
locale/language-aware (spec 14.8.5), and the spec's "active keys" (spec 6.2) — application-supplied
sort keys — are not yet wired.

Design constraints (unchanged project invariants): the core is **embeddable and
microcontroller-safe** (no heap in core, caller-owned buffers, bounded work, no mandatory heavy
dependency); keys are bounded (`CDB_TABLE_KEY_MAX`); `cdb_key_compare` stays a type-agnostic memcmp;
fail closed on anything unrepresentable rather than mis-order.

## Decision

Extend the `cdb_key.c` codec with order-preserving (or, for vectors, equality) encodings for the four
types, admit them in `indexable()` + `key_part()`, and add a string collation path — **all behind the
existing rank-tagged, memcmp-comparable key contract**, so the index and comparator are untouched.

### DECIMAL — full arbitrary-precision, order-preserving (owner: full now)

Encode under `CDB_KEY_RANK_DECIMAL` (a new rank between INT `0x30` and FLOAT `0x38`, or its own slot —
chosen so decimals interleave with numbers per the type-rank order the key already defines). The
encoding is value-based, not representation-based:

- **Normalise** the (scale, unscaled) pair to a canonical signed value: strip trailing-zero scale
  redundancy so equal values encode identically (`1.0` == `1.00`).
- Encode as **sign + order-preserving adjusted exponent + order-preserving significand digits**
  (the classic order-preserving decimal/BCD scheme used by e.g. PostgreSQL numeric sort support):
  a sign/class prefix orders negatives < zero < positives; within a sign, a biased adjusted exponent
  orders by magnitude; the significand is a terminated, order-preserving digit run (negatives
  complemented so larger magnitude sorts lower). Variable length — **no 10^38 bound** — with a
  per-key cap from `CDB_TABLE_KEY_MAX` (an over-long decimal key fails closed, as any over-long key
  does today).
- Decimal and INT/FLOAT keys compare **by numeric value** where they share the numeric rank region,
  so `INT 2`, `DECIMAL 2.0`, `F64 2.0` order consistently (cross-numeric-type range scans behave).

### ARRAY / OBJECT — lexicographic, canonical, escaped

- **ARRAY** under `CDB_KEY_RANK_ARRAY`: emit each element as its own rank-tagged sub-key, in element
  order, separated by a reserved **element terminator** with the existing string-escape scheme
  (`put_escaped`) extended to sub-keys, then an **end-of-array terminator**. A prefix array sorts
  before its extension (shorter < longer at the first differing position), exactly like string
  prefix ordering.
- **OBJECT** under `CDB_KEY_RANK_OBJECT`: **canonicalise field order** (sort fields by their
  order-preserving key) before emitting `(field-key, value-key)` pairs the same way, so two objects
  with the same contents in different declared order key equal. Nested arrays/objects recurse (bounded
  depth; over-deep/over-long fails closed).

### VECTOR — equality key only (owner: equality, no range)

Under `CDB_KEY_RANK_VECTOR`: a **canonical-bytes** key = rank + element-type tag + dims + the
canonicalised packed data (reusing `cdb_value`'s existing half/float canonicalisation so `-0.0`/`+0.0`
and NaN payloads don't split equal vectors). This gives the B-tree a correct **equality / uniqueness /
dedup** key; it is **documented as non-range** (two different vectors have an arbitrary but stable
relative order — never interpret a vector range scan as similarity). Nearest-neighbour stays with the
vector/ANN index. `indexable(VECTOR)` becomes true for unique/equality indexes.

### COLLATION — active keys now, built-in default later (owner: both)

- **Application active keys (spec 6.2), primary:** a new string key path
  (`cdb_key_string_collated` / an "active key" value kind) where the **application supplies the
  precomputed sort-key bytes** (from its own ICU/CLDR) and the core stores + compares them byte-wise
  under a collated-string rank. **Zero collation code / no ICU in the core** — the embeddable ethos
  holds; the DB never needs locale data. The raw-UTF-8 path stays the default for callers that don't
  supply a collation.
- **Built-in default collation, optional later (feature-flagged):** a small bundled default
  collation (a DUCET/CLDR subset) behind a build/feature flag, for callers who want locale-aware
  ordering without supplying keys. Gated so microcontroller builds exclude it. **Deferred to a
  later sub-slice** — not in the first collation slice.

## Slices (recursive, each feature-gated where it changes on-disk key form, each red→green tested)

- **S1 — DECIMAL key.** `cdb_key_decimal` (full arbitrary-precision, order-preserving) + `indexable`
  + `key_part` DECIMAL + cross-numeric ordering test (INT/DECIMAL/F64 interleave, scale-normalised
  equality, negative ordering, over-long fail-closed). Driveable first.
- **S2 — ARRAY / OBJECT keys.** `cdb_key_array` / `cdb_key_object` (lexicographic, canonical,
  escaped, bounded depth) + `indexable` + `key_part` + prefix/nesting/field-order-canonical tests.
- **S3 — VECTOR equality key.** `cdb_key_vector` (canonical bytes) + `indexable` for equality/unique
  indexes + exact-match / dedup / no-range tests.
- **S4 — Collation (active keys).** Application active-key string path + comparator + tests;
  built-in default collation behind a feature flag is a deferred S5.

Index node format, `cdb_key_compare`, and the B-tree are **unchanged** — every new encoding is just
more rank-tagged, memcmp-orderable bytes. A new key form that changes what lands on disk advertises an
incompatible feature flag only where an old build could otherwise mis-read a new key (decided
per-slice; most are additive, since a column simply becomes indexable).

## Consequences

- More column types become indexable (range for decimal/array/object; equality for vector),
  broadening the queries an agentic workload can push into the datastore instead of scanning.
- Collation becomes possible without pulling a heavy i18n dependency into the embeddable core
  (active keys), with an optional built-in path for convenience later.
- Risk is contained to `cdb_key.c` (+ the `indexable`/`key_part` gate and a few tests); the index,
  comparator, and every existing scalar key are untouched. Fail-closed on anything over-long,
  over-deep, or unrepresentable — never a silently mis-ordered key.

## References

- #65 (datamodel deferred caps), #40 (FR5 non-indexable types), #42. Spec 14.6.4 (decimal), 14.8.5
  (collation), 6.2 (active keys), 14.8 (keys/index). Builds on the existing `cdb_key.c` codec and
  `cdb_index.c` B-tree. Part of EPIC #32.
