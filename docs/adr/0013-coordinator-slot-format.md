# ADR-0013: Coordinator slot-format epic — held-ID ranges, dynamic slots, Step-6 primary election

- **Status:** Accepted — **COMPLETE.** C1 (held-ID ranges), C2 (dynamic slots), and C3 (Step-6 primary election) are all implemented, tested, and merged; both reviewer changes (in-memory `nslots` on re-election; non-blocking rank delay) landed in C3. The coordinator-slot-format epic (#67) is done.
- **Date:** 2026-12-01
- **Supersedes / Superseded by:** supersedes the **open** decisions of `docs/dev/plan-step6-coord-primary.md` (D4 + reviewer changes 1–2); that plan's decided content (D1–D3) is folded in here. — for forward refs.
- **Issues:** #67 (this epic), #42 (the deferred `CDB_COORD_MAX` note).

## Context

The coordinator's slot format in `src/cdb_coord.h` / `cdb_coord.c` carries three hard-coded
limits, all bound to the same 512-byte slot half and the `cdb_coord.h` layout. Lifting them one
at a time would churn the same on-disk format three times, so they share **one** ADR and a single
format bump.

**Current on-disk slot half** (`cdb_coord_encode`, exact offsets, `CDB_COORD_HALF = 512`, spec
14.5.2):

| off | field | off | field |
|---|---|---|---|
| 0 | magic `\x89 C D B C R D \n` (8) | 96 | `req_time` u64 |
| 8 | byte order (1) | 104 | `x_total` u64 |
| 9 | epoch `COORD_EPOCH` (1) | 112 | `cts` u64 |
| 10 | `slot` u16 | 120 | `x` u64 |
| 12 | `role` u8 | 128 | `issued` u64 |
| 13 | `flags` u8 | 136 | `clock` u64 |
| 14 | `priority` u16 | 144 | `pinned` u64 |
| 16 | `db_id` (16) | 152 | `nblocks` u8 |
| 32 | `session` (16) | 153 | reserved (7) |
| 48 | `principal` u64 | **160** | **`blocks[21]`** — `{store u64, first u64}` ×16 B = **[160,496)** |
| 56 | `beat` u64 | 496 | `status_start` u64 |
| 64 | `beat_time` u64 | 504 | reserved (4) |
| 72 | `seq_hwm` u64 | 508 | **CRC32C over [0,508)** |
| 80 | `tx_hwm` u64 | | |
| 88 | `req_kind` u8, 89 `status_op` u8 | | |
| 90 | `heat` u16, 92 `estimate_ms` u32 | | |

**Limit 1 — per-tx held-ID ceiling (C1).** Held entry IDs are `CDB_COORD_MAX_BLOCKS = 21` fixed
blocks of `CDB_COORD_ID_BLOCK = 1024` consecutive IDs each → a **21,504-ID per-tx ceiling**
(spec 5.9.3, 14.5). `cdb_coord_rec` carries `uint8_t nblocks` + a fixed `struct cdb_coord_block
blocks[21]` ({`store` u64, `first` u64}, implicit count 1024). The block region is exactly
`[160, 496)` = 336 bytes.

**Limit 2 — compile-fixed slot count (C2).** `CDB_COORD_MAX = 64` fixes the tracked coordinator
count at build time (spec 5.2, 14.5.1; `#42` FR4.8 DEFER note in the header). Peers and the
held-all lock array are inline `[64]`; `cdb_coord_config.max_coords` caps at `CDB_COORD_MAX`.

**Limit 3 — no durable primary record / Step-6 election (C3).** There is no `coord/primary`
record and no liveness Step-6 re-election (spec 5.2, 5.9.5, 14.5.1). The coordinator runs in
**lock mode** (the environment has the lock hook, spec 5.8) or **fallback mode** (lobby append →
settle → choose, spec 5.5).

**Prior design.** `docs/dev/plan-step6-coord-primary.md` ("written, not approved, not started",
reviewed by session combolite-88) covers Limits 2+3. Owner decisions **D1–D3** are decided there;
**D4** (the `coord/primary` PROPOSALS in its §2/§4) and the reviewer's **two changes** were
**OPEN**. This ADR adopts and supersedes those open points and folds in the decided content.

## Decision

Lift all three limits in **one slot-format revision**, delivered as three feature-flagged slices
**C1 → C2 → C3** (see Slice plan). The chosen forks:

### FORK A — one ADR, three slices (chosen)

- **Chosen:** a single ADR + a single format bump, sliced C1→C2→C3 (shared slot half + the
  `cdb_coord.h` rewrite).
- **Pro:** one `CDB_FEATURE_*` gate and one format version; no triple churn of the on-disk layout;
  C1 (the format change) lands the byte-level decisions C2/C3 then build on.
- **Con:** a larger single decision surface than three small ADRs.
- **Rejected — three separate ADRs/format bumps:** each of C1/C2/C3 would re-open the same 512-byte
  budget and compatibility gate; three incompat bumps churn every reader. Not chosen.

### FORK B — held-IDs as a fixed `(start, count)` range array (chosen; C1)

- **Chosen:** replace the 21 fixed 1024-ID blocks with a **bounded fixed array of
  `(store, start_id, count)` ranges** in the same `[160, 496)` region. One range covers a huge
  contiguous span, lifting the practical per-tx ceiling by orders of magnitude while staying
  bounded and no-heap.
- **Pro:** Efficiency tenet preserved (fixed size, no heap, same slot half, same CRC coverage);
  a sequential claim coalesces to **one** range instead of 21 blocks; lifts 21,504 → effectively
  unbounded contiguous IDs per range.
- **Con:** a residual structural bound remains — **14 non-adjacent spans** per slot (below); claim
  logic gains coalescing and canonicalization.
- **Rejected — variable-length / overflow-paged range list:** unbounded growth breaks no-heap-in-core
  and the fixed 512-byte half; needs an extent and a second CRC surface. Not chosen.
- **Rejected — keep 1024-blocks, just raise the count:** does not fit the 512-byte half past ~21
  and still caps at `n × 1024`; does not lift the ceiling by orders of magnitude. Not chosen.

**C1 on-disk layout (decision-complete).** The `[160, 496)` = 336-byte region becomes a fixed
array of **`CDB_COORD_MAX_RANGES = 14`** range entries, **24 bytes** each (`14 × 24 = 336`, the
region fills exactly — no new reserved gap):

| off within entry | field | width |
|---|---|---|
| +0 | `store` | u64 |
| +8 | `start_id` (first held entry ID) | u64 |
| +16 | `count` (consecutive IDs held; `count ≥ 1`) | u64 |

- The `nblocks` byte at **152** is reused as **`nranges`** (`0 ≤ nranges ≤ 14`). Entry `i` lives at
  `[160 + 24·i, 160 + 24·(i+1))`.
- **Ordering / canonicalization (enforced on decode).** Entries are sorted ascending by
  `(store, start_id)`; **non-overlapping**; and **maximally coalesced** — no two entries with the
  same `store` where `a.start_id + a.count == b.start_id` (adjacency must already be one range).
  `count == 0` is invalid. Unused tail entries `[160 + 24·nranges, 496)` **must be zero**.
- **CRC32C** stays at **508** over **`[0, 508)`** — it already covers the range region; no new
  checksum surface. `status_start` (496), the 504–508 reserved (4), and 153–159 reserved (7) are
  unchanged.
- **Claim / hold / release semantics.** A tx claiming `count` consecutive IDs for `store` at
  `start_id` inserts a range; if it is adjacent to an existing same-`store` range (`start_id ==
  r.start_id + r.count` or `r.start_id == start_id + count`) the two **coalesce** into one entry,
  keeping the array ≤ 14. If no slot is free and no coalesce applies → the claim is refused
  (the tx must split or back off; same fail-closed shape as the old block exhaustion). **Release**
  on commit/abort drops the tx's ranges from its slot record (a partial release splits a range into
  ≤ 2, re-canonicalized before write).
- **Crash-consistency.** A torn slot half fails the CRC at 508 → **`CDB_E_CORRUPT`** (fail-closed,
  never a partial/garbage range). A canonicalization or `nranges > 14` or nonzero-reserved
  violation → **`CDB_E_MALFORMED`** (14.6.5). Writes stay the existing **double-half** scheme
  (`next_half` alternation): a torn write leaves the previous good half readable.
- **New explicit bound.** `CDB_COORD_MAX_RANGES = 14` **non-adjacent** spans per slot; each span up
  to `2^64 − 1` consecutive IDs. The old 21,504-ID per-tx ceiling is replaced by "14 distinct
  non-adjacent runs" — see Consequences for the residual bound.

### FORK C — adopt all three open Step-6 decisions (chosen; C2 provides the slots, C3 the election)

Adopt D4 and **both** reviewer changes from the prior plan (they were OPEN; this ADR decides them).

- **Reviewer change 1 — re-election writes the in-memory `nslots`.** On re-election the new primary
  writes the `nslots` **it adopted at join (held in memory)**, never a value read back from the
  possibly-torn record (the plan's own kill sweep can kill a primary mid-rewrite). Preserves spec
  5.2 "the number never changes while in use."
  - *Rejected alternative — read `nslots` back from the record before rewriting:* a torn record
    yields a bad count that then becomes authoritative; slots drop out of range and never merge.
    Not chosen.
- **Reviewer change 2 — non-blocking rank delay.** The `settle × rank` election back-off is **not**
  slept inside `beat_body` (an application call). Instead the coordinator records the **earliest
  next-try time** and checks it at each beat. Avoids the long-sleep-in-an-application-call stall
  class that caused the original bug (Speed / reliability tenet).
  - *Rejected alternative — sleep `settle × rank` in `beat_body`:* blocks the caller's thread for
    up to `settle × rank`; this is exactly the stall the original bug exhibited. Not chosen.

**D4 — `coord/primary` record layout (decision-complete, spec 14.5.1).** One 512-byte record,
written in place then synced; the coord directory is synced after the file is created:

| off | field | width |
|---|---|---|
| 0 | magic `\x89 C D B P R I \n` | 8 |
| 8 | byte order (the archive's, as slot files) | u8 |
| 9 | epoch = 1 | u8 |
| 10 | primary `slot` | u16 |
| 12 | `nslots` | u16 |
| 14 | reserved | 2 |
| 16 | `db_id` | 16 |
| 32 | `session` | 16 |
| 48 | reserved | 460 |
| 508 | CRC32C over `[0, 508)` | u32 |

Error mapping (fail-closed):
- Wrong magic, byte order, CRC, `db_id`, or epoch ⇒ treated as **torn/missing**.
- **Torn/missing while locked:** re-read each settle interval **up to the dead timeout**, then
  **`CDB_E_BUSY`** (D3, decided).
- **`nslots < highest-slot-with-a-file + 1`** ⇒ **`CDB_E_CORRUPT`**.
- **Nonzero reserved bytes** ⇒ **`CDB_E_MALFORMED`** (14.6.5).

**Election sequence (lock mode, in `beat_body`, on the engine's thread — never the responder's):**
1. A subordinate **test-locks** `coord/primary`; **BUSY** ⇒ the primary lives → done this beat.
2. With the lock: **rank** = count of live subordinates with a **lower** priority value, counted
   **as of this process's last scan**; an **extra `settle × rank`** covers a stale view (PROPOSAL,
   adopted).
3. **Rank 0** ⇒ keep the lock, become primary at once: rewrite the record with this slot and the
   **in-memory `nslots`** (reviewer change 1), set `role = CDB_COORD_PRIMARY (2)` in the slot
   record, keep the clock (`follow_clock` holds it at/ahead of the old primary's).
4. **Rank > 0** ⇒ release the lock, set the **earliest next-try time** to `now + settle × rank`
   (reviewer change 2, non-blocking), retry at a later beat. A loser re-reads the record.
- **Fallback mode (no lock hook):** election stays **append → settle → choose** (spec 5.5); the
  elected primary **also writes `coord/primary` unlocked** (D2, decided), trusted while its slot
  heartbeats. A **fallback joiner that finds a valid record adopts its `nslots` and never claims
  primary while that primary's slot heartbeats** (PROPOSAL, adopted).

### C2 — dynamic slots (folds plan D1–D3, decided)

- **Drop** `CDB_COORD_MAX` and the inline `peers[64]` / `held[64]`; add
  **`CDB_COORD_SLOTS_MAX = 65534u`**.
- `cdb_coord` gains published **`nslots`**, **`hi`** (one past the highest slot with a file, from
  the last listing), **`primary_lock`**, and a **per-slot block** (peers, held ranges, slot bitmap)
  allocated **once** when the count is known (~180 B/slot: ~11 KB at 64, ~12 MB at 65,534).
- **Work memory is caller-owned (D1).** New `cdb_db_config` fields **`coord_work` / `coord_work_size`**
  (appended; `binding.py` + its size check updated). **Host** falls back to **env alloc** (freed at
  leave). **mcu / no alloc hooks:** caller buffer; **missing or too small ⇒ `CDB_E_OUT_OF_BUDGET`
  at open**, sized by the new **`cdb_coord_work_size(nslots)`**.
- `cdb_coord_config.max_coords`: **`0` = profile default (host 64, mcu 2)**, capped at **65,534**.
- New accessors: **`cdb_coord_work_size(nslots)`**, **`cdb_coord_peer_at(c, s)`** (tests),
  **`cdb_coord_primary_slot(c)`**.
- `scan` keeps a **bitmap** in the block (not a `uint64_t`); `on_name` parses **1–5 digit** slot
  names (2 today). **Slot loops run to `c->hi`**; **`PRIORITY_LIMIT = 2 * nslots`**; the fallback
  join's `lost_slots` mask becomes the bitmap.
- `merge_journals` moves from a fixed `jcursor cur[CDB_COORD_MAX]` to cursors for **slots that have
  journal files only** (from the work block or env alloc), reading only **listed** slot files
  (never 0..65,534 opens); its loops move to `c->hi`. `cdb_db` shrinks (peers move out); gains the
  work pointer + an owned flag.
- **Join sizing (D1–D3):** lock mode with `coord/lock` held shared — try `coord/primary` exclusive;
  BUSY ⇒ read the record and **adopt its `nslots`**; got it with a valid old record + a live slot ⇒
  re-election keeping the count (reviewer change 1); got it with nobody alive ⇒
  `nslots = max(config, highest-slot-with-files + 1)` capped at 65,534, write the record; then take
  the lowest free slot below `nslots`.

### Lifecycle & graceful shutdown (close / termination / draining)

The coordinator has an explicit, ordered **leave/close** path, and this ADR makes its draining and
resource-release behavior a design constraint for C1–C3 (reliability / Speed tenet — a shutdown
that strands the baton or leaves a stale primary bit is a bug):

- **Stop accepting new work first.** On `cdb_coord_leave` / process shutdown the coordinator stops
  taking the baton and stops issuing new ID-range claims before any teardown — no new work is
  admitted once draining begins (fail-closed: a refused new claim returns the normal busy/budget
  error, it is never silently queued).
- **Drain in-flight work.** An in-flight commit/reconcile is allowed to **finish or checkpoint** to
  a crash-consistent point before the slot is released; the shared **responder thread** (and, in the
  concurrent build, any background job) is signalled and **joined** so no half-written slot half or
  `coord/primary` rewrite is left in flight. The non-blocking rank delay (reviewer change 2)
  guarantees draining never has to wait on a sleeping `beat_body`.
- **Release held ranges** on commit/abort of the draining tx — the slot record's range array is
  emptied (C1 release semantics) so no IDs stay falsely held after exit.
- **Release resources in order.** Release the per-slot **held-all** locks (if `holding_all`), the
  **`slot_lock`**, and the **`primary_lock`**; under **`hold_all` the last close removes
  `coord/primary`** (before `rmdir`) and the slot file, then releases **`dir_lock`** and `rmdir`s
  `coord/`. The caller/env **work buffer** is freed (env-alloc) or returned to the caller
  (caller-owned, never freed by the core) and the owned flag cleared.
- **Crash during drain = fail-closed, not corruption.** A kill mid-drain (e.g. primary killed
  mid-rewrite) leaves a torn slot half or `coord/primary` that the next reader rejects
  (`CDB_E_CORRUPT` / re-read→`CDB_E_BUSY`); survivors re-elect and the stale-primary bit is cleared
  per spec 5.2. Draining is **best-effort-then-safe**: it reaches a clean close when it can, and a
  hard kill still leaves only states the readers already reject.

## State model & transitions (explicit FSMs — valid transitions, illegal-state rejection, idempotency, race-safety)

The three slices all mutate **shared, crash-corruptible, multi-writer** state, so this ADR fixes
each piece of that state as an **explicit finite-state machine**: the legal states, the exact
(state × event) transitions, and how every *illegal* state or transition is **rejected** rather than
silently entered (`@~/.claude/rules/topic-state-management.md`). Three design rules bind all of
them: **(i) make illegal states unrepresentable** (closed enums + bounded arrays + canonical-only
on-disk form); **(ii) every transition is race-safe** — serialized by the single-writer baton or an
explicit lock, published atomically, and read lock-free only after it is durable; **(iii) every
transition is idempotent** — re-applying it (retry, replay, crash-restart, duplicate beat) converges
to the same state or is a no-op.

### FSM-1 — coordinator membership / `role` (per process)

The slot record's `role` u8 is a **closed enum** — no other value is representable, and a decoded
record with an unknown `role` is `CDB_E_MALFORMED` (14.6.5), so an illegal role can never be acted
on. In-memory the process also carries `UNJOINED` / `JOINING` / `DRAINING` / `LEFT` (not on disk).

| # | From | Event / guard | To | Effect | Race-safety & idempotency |
|---|---|---|---|---|---|
| T1 | `UNJOINED` | `cdb_coord_join` | `JOINING` | take `coord/lock` shared (lock mode) or append to lobby (fallback); size & adopt `nslots` (see C2 Join sizing) | sizing is under the lock / settle window; re-entrant join from `UNJOINED` only — a second join on a non-`UNJOINED` process is **rejected** (returns the current handle, no re-size) |
| T2 | `JOINING` | took lowest free slot, a valid primary heartbeats | `SUBORDINATE` (`role` stays `CDB_COORD_SUBORDINATE = 1`) | write own slot half with `nslots` **adopted** from the record (reviewer change 1 — never re-derived) | the chosen slot is claimed by an atomic slot-file create; a lost race ⇒ retry the next free slot, not a dup |
| T3 | `JOINING` | lock mode, rank 0 **or** fallback append→settle→choose wins, no live primary | `PRIMARY` (`role = CDB_COORD_PRIMARY = 2`) | write `coord/primary` with this slot + **in-memory `nslots`** | holds `primary_lock` (lock mode) / trusted-while-heartbeating (fallback); writing the same record twice is a no-op (same bytes, same CRC) |
| T4 | `SUBORDINATE` | Step-6 beat: primary slot stale **and** this process is rank 0 under `primary_lock` | `PRIMARY` | re-election: rewrite `coord/primary` (in-memory `nslots`, reviewer change 1), set `role = PRIMARY` in slot half | guarded by the **test-lock** on `coord/primary` (T-reject-A); if already primary, re-election is a **no-op** (idempotent beat) |
| T5 | `SUBORDINATE` | Step-6 beat: rank > 0 | `SUBORDINATE` (self-loop) | release the lock; set **earliest next-try = now + settle × rank** (reviewer change 2, non-blocking) | records a timestamp only — never sleeps in `beat_body`; re-checking the same next-try each beat is idempotent |
| T6 | `PRIMARY` | Step-6 beat: own slot still heartbeats | `PRIMARY` (self-loop) | hold the clock at/ahead of prior primary (`follow_clock`); no rewrite unless `nslots`/slot changed | self-loop is a pure no-op; `nslots` **may not change** (invariant I1) |
| T7 | `SUBORDINATE`/`PRIMARY` | `cdb_coord_leave` / shutdown | `DRAINING` | stop admitting new work & new range claims (fail-closed busy/budget on new asks) | see Lifecycle; entering `DRAINING` twice is a no-op |
| T8 | `DRAINING` | in-flight drained, resources released in order | `LEFT` | release held ranges (FSM-2), `slot_lock`, `primary_lock`; last-close under `hold_all` removes `coord/primary` then the slot file | release is idempotent — a crash mid-release leaves only reader-rejected torn state (fail-closed), survivors re-elect |

**Rejected (illegal) transitions — fail closed, never entered:**
- **T-reject-A — SUBORDINATE→PRIMARY without the lock / while primary lives.** A subordinate that
  test-locks `coord/primary` and gets **BUSY** does **not** elect (the primary is alive) → stays
  `SUBORDINATE` (step 1 of the election sequence). Writing `coord/primary` is **only** reachable
  while holding `primary_lock` (lock mode) or via append→settle→choose (fallback) — there is no code
  path that writes it otherwise.
- **T-reject-B — JOINING→PRIMARY while a primary's slot heartbeats (fallback).** A fallback joiner
  that finds a **valid** `coord/primary` **adopts its `nslots`** and **never claims primary** while
  that primary's slot heartbeats (PROPOSAL, adopted) → takes a subordinate slot instead.
- **T-reject-C — changing `nslots` while in use.** Any transition that would publish a different
  `nslots` than the adopted-at-join value is **forbidden** (invariant I1, spec 5.2) — a record read
  back with `nslots < highest-slot-with-a-file + 1` ⇒ `CDB_E_CORRUPT`; a re-elected primary always
  writes the **in-memory** count (reviewer change 1), so a torn count can never become authoritative.
- **Unknown `role` / future epoch** on decode ⇒ `CDB_E_MALFORMED` / `CDB_E_UNSUPPORTED` — the record
  is not promoted to any live state.

### FSM-2 — held-ID range, per `(slot, store)` entry (C1)

Each held-ID span is a `(store, start_id, count)` entry with **two** states — **ABSENT** or
**HELD** — and the on-disk array is **only ever the canonical form** (sorted, non-overlapping,
maximally coalesced, `count ≥ 1`, zero tail). A non-canonical array is unrepresentable *as a valid
record*: decode **rejects** it with `CDB_E_MALFORMED` before any claim/release acts on it, so the
claim/release logic always operates on a known-good array (parse-don't-validate).

| From | Event | To | Effect | Idempotency / race-safety |
|---|---|---|---|---|
| ABSENT | **claim** `(store, start_id, count)`; adjacent to a same-`store` HELD range | HELD (coalesced) | the two merge into **one** entry (`start_id == r.start_id+r.count` or `r.start_id == start_id+count`), array stays ≤ 14 | re-claiming an already-held span is absorbed by coalescing → **no-op** (same canonical array) |
| ABSENT | **claim**; not adjacent; a free entry exists | HELD (new entry) | insert, re-canonicalize (sort) | — |
| ABSENT | **claim**; array full (14) and no coalesce | ABSENT (**refused**) | claim **rejected** (tx splits or backs off) — same fail-closed shape as the old block exhaustion | refusal is pure; no partial write |
| HELD | **release** (commit **or** abort) full span | ABSENT | drop the entry, re-canonicalize | commit and abort both converge to ABSENT; releasing an already-released span is a **no-op** |
| HELD | **release** a sub-span | HELD (split ≤ 2) | split into ≤ 2 entries, re-canonicalize before write | re-applying the same partial release is a no-op |

**Publish / race-safety.** All claim/hold/release happen under the **single-writer baton** (only the
baton holder mutates its slot half), so there is no concurrent writer to a given slot record.
The write uses the existing **double-half `next_half` alternation**: the new canonical array is
written to the inactive half and the CRC32C at 508 makes it the active half **atomically** —
lock-free readers see either the old or the new canonical array, **never** a torn/intermediate one.
A torn write ⇒ CRC fail ⇒ `CDB_E_CORRUPT`, previous good half still readable (crash-consistency).

### FSM-3 — `coord/primary` record (durable election state, C3)

A `coord/primary` file is in exactly one **validity** state to a reader: **VALID**, **TORN/MISSING**,
or **MALFORMED** — decided purely by its self-describing header + CRC (illegal content is not a
fourth live state, it maps to an error):

| Reader observation | Resolved state | Mapping |
|---|---|---|
| magic + byte-order + epoch=1 + CRC ok + `db_id` match + `nslots ≥ highest+1` | **VALID** | adopt `nslots`; trust primary while its slot heartbeats |
| wrong magic/byte-order/CRC/`db_id`/epoch, or absent | **TORN/MISSING** | while locked: re-read each settle interval **up to the dead timeout** → then `CDB_E_BUSY` (D3) |
| valid header but `nslots < highest-slot-with-a-file + 1` | **CORRUPT** | `CDB_E_CORRUPT` |
| nonzero reserved bytes | **MALFORMED** | `CDB_E_MALFORMED` (14.6.5) |

The only **writer** transition into VALID is **T3/T4** above (hold `primary_lock`, write own slot +
in-memory `nslots`). Writing is idempotent — the same `(slot, nslots, db_id, session)` yields
byte-identical content and CRC, so a retried or duplicated write is a no-op; a crash mid-rewrite
leaves TORN (reader-rejected), and survivors re-elect to a fresh VALID.

### Invariants (make illegal states unrepresentable)

- **I1 — `nslots` is immutable while the store is in use** (spec 5.2): adopted once at join, always
  written from memory (reviewer change 1), and any smaller read-back ⇒ `CDB_E_CORRUPT`.
- **I2 — on-disk arrays exist only in canonical form**: the range array (sorted/non-overlapping/
  coalesced/zero-tail) and `nranges ≤ 14`; a violation is `CDB_E_MALFORMED`, caught on decode.
- **I3 — closed enums**: `role` and the record epochs are closed sets; an unknown value is an error,
  not a state.
- **I4 — at most one PRIMARY**: enforced by `primary_lock` (lock mode) / the live-slot-heartbeat
  trust rule (fallback) + T-reject-A/B; a second claimant is refused, never admitted.

## Compatibility

- **`CDB_FEATURE_*` incompat gate.** The new slot format is announced by a new **incompatible**
  feature bit (`CDB_FEATURE_COORD_RANGES`, in the archive's incompatible-feature set). An **old
  build that does not understand the bit refuses to open** the store rather than misreading the new
  slot half or `coord/primary` (fail-closed; never a silent misparse). The epoch byte stays the
  per-record guard (`COORD_EPOCH` on the slot half, epoch = 1 on `coord/primary`): a reader seeing a
  future epoch returns `CDB_E_UNSUPPORTED`.
- **Per-file format.** Each `coord/<slot>` and `coord/primary` file is **self-describing** from its
  header — magic + byte-order byte + epoch — so the on-disk format is derived from the file itself,
  not an external version. The incompat feature bit lives in the archive header; the record epochs
  gate the individual coordinator files. A store written by the new format cannot be opened by a
  build lacking the feature bit; a store written by the old format has no `coord/primary` and uses
  the block layout, which the new build detects by epoch and (for a one-way upgrade) rewrites on
  first join.

## Slice plan (C1 → C2 → C3)

Each slice is **feature-flagged**, lands independently green (`build-cuda` / the C battery at the
`core-cpu-debug` preset, ASan+UBSan; TSan for the concurrent build), and ships its own
**N-writer / fault / crash** tests. **C1 is foundational and independently landable** (the format
change the others build on).

- **C1 — held-ID ranges (foundational, independently landable).**
  - *Code shape:* `cdb_coord_rec` block array → range array; `cdb_coord_encode`/`decode` for the 24-B
    entry + canonicalization checks; claim/hold/release + coalescing; the `CDB_FEATURE_COORD_RANGES`
    gate.
  - *Test expectations:* round-trip encode/decode of 0..14 ranges; **fuzz** the decoder (arbitrary
    512-B halves ⇒ only `CDB_E_CORRUPT`/`CDB_E_MALFORMED`/`CDB_OK`, never a hang/garbage —
    ASan/UBSan); canonicalization negatives (out-of-order, overlap, non-coalesced-adjacent,
    `nranges > 14`, nonzero tail ⇒ `CDB_E_MALFORMED`); **torn-half crash** sweep ⇒ `CDB_E_CORRUPT`,
    previous good half still readable; coalescing (adjacent claims collapse to one range, a split
    release yields ≤ 2); the new 14-range bound enforced.
- **C2 — dynamic slots.**
  - *Code shape:* remove `CDB_COORD_MAX`, add `CDB_COORD_SLOTS_MAX` + per-slot block + work memory
    (`coord_work`/`coord_work_size`, `cdb_coord_work_size`); bitmap scan + 1–5-digit names; loops to
    `hi`; `merge_journals` journal-only cursors; accessors.
  - *Test expectations:* sizing at 2 / 64 / 65,534; **`CDB_E_OUT_OF_BUDGET`** on a missing/too-small
    caller buffer at open; a pending journal in slot `k ≥ config` reopened with a smaller
    `max_coords` ⇒ `nslots = k + 1` and the journal merges **exactly once**; N-writer runs at counts
    > 64; scan reads only listed files (no 65,534-open storm).
- **C3 — Step-6 primary election.**
  - *Code shape:* `read_primary`/`write_primary`/`take_primary` + the rank election in `beat_body`;
    `hold_all` takes/removes `coord/primary`; the non-blocking next-try time; the fallback-joiner
    adopt rule.
  - *Test expectations (fold plan §5 negatives):* three processes, primary killed ⇒ lowest-priority
    rank-0 wins, **same `nslots`**, commits keep merging by stamp; primary killed **with and without**
    the baton; primary killed **mid-rewrite** (two deaths) ⇒ survivors re-elect clean; a host-thread
    test with real `flock`. **Negative checks that must be caught:** re-elected primary publishing its
    own config count ⇒ slot out of range, never merges; dropped "highest-slot+1" raise ⇒ same; skipped
    CRC ⇒ garbage `nslots`; dropped `settle × rank` ⇒ the rank test fails; a long sleep reintroduced in
    `beat_body` ⇒ the stall-detection test fails.

## Tenets

- **Efficiency.** Bounded and **no-heap-in-core**: C1 keeps the same 512-B slot half and a fixed
  14-entry range array (no growth, no new CRC surface); C2's per-slot work memory is **caller-owned**
  (host env-alloc fallback only), sized by `cdb_coord_work_size`, with `CDB_E_OUT_OF_BUDGET` as the
  fail-closed path — the embeddable (default) build keeps its no-malloc-in-core gate; scans read only
  listed files.
- **Speed.** Resolution stays **lock-free read-mostly** (ADR-0008 pattern): readers see a published
  `nslots` + the slot bitmap without global serialization. The **non-blocking rank delay** (reviewer
  change 2) removes the `settle × rank` sleep from the application call path; draining never waits on
  a sleeping `beat_body`. No performance regression on the merge/commit path (loops to `hi`, journal-
  only cursors) — measured against the Speed-tenet perf gate.
- **Security.** Every new on-disk field is **CRC32C-covered** ([0,508)); torn slot halves ⇒
  **`CDB_E_CORRUPT`**, torn/missing `coord/primary` while locked ⇒ re-read to the dead timeout then
  **`CDB_E_BUSY`**, nonzero reserved ⇒ **`CDB_E_MALFORMED`**, `nslots < highest+1` ⇒ **`CDB_E_CORRUPT`**
  — **fail-closed** on every corruption. The range array and `coord/primary` are **new parse surfaces**
  on multi-process shared files (untrusted/crash-corruptible input) and carry the **fuzz + fault/crash**
  battery (ASan/UBSan; TSan threaded). The `CDB_FEATURE_*` incompat gate stops an old build from
  silently misreading the new format.

## Consequences

- **Residual per-tx bound after C1.** The 21,504-ID ceiling is lifted to **14 non-adjacent spans per
  slot**, each up to `2^64 − 1` consecutive IDs — practically unbounded for contiguous allocation, a
  hard structural bound only for highly fragmented (14+ non-adjacent runs) claims, which must split or
  back off. This is the deliberate "still a bound, but orders of magnitude higher" trade of FORK B.
- **Supersedes the open plan decisions.** This ADR adopts and **supersedes the open points of
  `docs/dev/plan-step6-coord-primary.md`** (D4 + reviewer changes 1–2); D1–D3 are folded in. That plan
  stays as historical context; its open decisions now live here.
- **One incompat bump.** A single `CDB_FEATURE_COORD_RANGES` gate; new stores are unreadable by old
  builds (intended — the slot half and `coord/primary` are genuinely incompatible). Old stores upgrade
  on first join under the new build.
- **Larger memory at high counts** (~12 MB of caller/env work at 65,534 slots) and a wider parse
  surface; both are bounded, caller-owned, and covered by the adversarial battery.
- **Follow-ups (not this epic):** the spec-text edit for D3's 14.5.1 wording (separate `docs_`
  branch — referenced, not performed here); fault-env caps (`CDB_FAULTENV_MAX_FILES` 16→18,
  `MAX_LOCKS` 16→20) as a C2/C3 implementation consequence; device-class timing values (64/2 are
  placeholders, spec 5.9.6).

## References

- **Spec:** 5.2 (slot count / primary), 5.8 (lock vs fallback modes), 5.9.3 (held-ID blocks), 5.9.5
  (Step-6 join/election), 14.5 (slot format), 14.5.1 (`coord/primary`), 14.5.2 (512-B half), 14.6.5
  (malformed-record mapping).
- **Prior plan:** `docs/dev/plan-step6-coord-primary.md` (D1–D3 folded in; D4 + reviewer changes
  adopted and superseded here).
- **ADR-0008** — zoned file / lock-free read-mostly concurrency pattern reused for slot resolution.
- **ADR-0010 / ADR-0012** — async serving layer + dual-build core (the concurrent build's TSan +
  background-job draining).
- **Issues:** #67 (this epic), #42 (`CDB_COORD_MAX` deferred note).
