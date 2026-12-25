# Section 19: Replication between copies

Status: **Draft, to be redesigned.** The decisions below were confirmed, but a second review (2026-11-05) found that several of them don't yet fit together; the open questions list what must be settled before anything here is built. The byte layouts in 14.21 are withdrawn until then. (2026-12-24: the **one-clock**, **key-versions-across-copies**, **epochs** and **held-changes** questions are resolved — see 19.4, 19.8 and the resolved notes below; two open questions remain.)

Depends on: 4 (catalog), 5.9 (processes and reconciliation), 6 (keys and links), 8 (documents), 9 (relational), 10 (time series), 12 (security), 14.4 (delta records).

## Purpose

A database is a single file on one host, and processes on that host share it through the file (Section 5). Replication is something else: **separate copies** of a database, usually on different hosts, that exchange their changes so that they converge. Governance records and agent memory can then follow a developer between machines, or be shared by a team.

Replication adds no server, daemon or broker, and no copy ever opens another copy's file. The library produces and consumes **slices** of changes; how a slice travels (a file, a socket, a sync service) is the application's business. Scope stays as in the hard constraints: one database is never accessed from more than one host.

This section was written after a first implementation (the CRDT helpers and `cdb_db_crdt_export_slice` / `cdb_db_crdt_import_slice`), which replays changes in arrival order and keeps its state in memory. That implementation is to be reworked to match. Its state was never persisted, so no file holds anything to migrate.

## Confirmed decisions

### 19.1 Copies and the replication group

- **A copy** is a database file that takes part in replication. Copies of one database form its **replication group**.
- **Creating a replica.** A new copy is made from an existing one by a dedicated call, never by copying the file alone. The call gives the new copy its own **copy number** and its own database ID; the group shares a **group ID** (14.21.1).
- **Copying the file is not a replica.** A plain copy of the file that goes on being written beside the original, or a restored backup, is a **fork**: it has the original's copy number, and its clock and vector may have gone back. Its encryption is safe, because every session writes under its own salt (12.1), and replication tells its changes apart by epoch (19.4).
- **Copy numbers** are 16 bits. The first copy holds all of them. A copy creating a replica hands it **half of its remaining copy numbers**, so numbers are never handed out twice and no copy needs to ask another.
- **Group size.** A per-database limit on the number of copies in the group, set when the database is created (default 32). A replica beyond it is refused. The version vector (19.4) is bounded by it, so it fits in fixed memory and in one page.
- **Retiring a copy** removes it from the group, so that tombstones it has not seen can be purged (19.6). A retirement is a signed group event, made by a member with the `admin` permission on the database (12.5) and relayed in handshakes (19.6) until every member has it. A retired copy's later messages are refused.
- **64-bit files only.** IDs carry the copy number (19.2), which needs 64-bit IDs. Files with 32-bit addresses and compact files (Section 13.4) can't replicate.

### 19.2 Unique IDs across copies

Every ID a replicated object or entry takes is unique across the group: **its top 16 bits are the copy number** of the copy that allocated it, and a counter local to that copy fills the rest. This covers stores, entries, link types, procedures, roles and principals. IDs keep their width, and every existing reference format stays as it is. An ID allocated by a database that never replicates has 0 in its top bits.

### 19.3 What replicates

- **Stores opt in.** A store is marked replicated when it is created, or later. Its data replicates, and so do the catalog objects it needs: its record, schema history, field dictionary, and the link types whose ends it holds.
- **Other stores stay local.** Only replicated stores pay for per-field clocks and tombstones (19.5, 19.6).
- **Relaying.** A copy exports every change it holds for its replicated stores, its own and those it received, filtered by what the receiver has already seen (19.4). Any connected pattern of syncs then converges: A with B and B with C is enough for A and C.

### 19.4 Clocks and version vectors

- **One clock, stamped at commit.** Every replicated change takes a single **hybrid-logical-clock (HLC) time**, and all the changes of one transaction take the **same** time: the time of their commit. It has three parts — the commit's physical wall-clock time in nanoseconds (the commit stamp of 5.9.4), a logical counter that breaks commits sharing a nanosecond, and the origin copy number as the final tiebreak — so times are **totally ordered** across the group. The copy's clock advances to each commit's time and past every time the copy receives, up to the drift bound (below). Because the clock already dominates every time the copy has applied, local or received, a commit's time is necessarily **after every path's current time** (19.5): a local write supersedes what it overwrites, even a value stamped by a fast clock, without the writer reading each path's clock. The copy's own changes are therefore stamped in commit order — the order they became visible, whichever process made them — and filtering a slice by clock time never skips one.
- **Identity is separate from order.** A change's HLC time orders it against other writes to the same path; it does **not** identify it. Every replicated change — and every link add (19.5) — has an **identity**: its **origin copy number, its epoch, and an ordinal**, where the ordinal is a **per-copy monotonic counter** assigned when the change is written. The identity is unique across the group on its own, so it never collides, and it is known at **write** time: the replication record (kind 7) a transaction writes carries its changes' identities, while their shared HLC time is assigned and journaled only at **commit**, with the commit stamp. Export reads both. This settles the old split in which a process had to write its record before it could know the final stamp, and in which an `(origin, epoch, clock, ordinal)` identity could collide — identity no longer depends on the clock.
- **Epochs.** A copy has one **epoch** per interval it is open for writing. The first process to open the copy for writing mints a random 8-byte epoch (drawn with its session salt, 12.1) and records the epoch it continues from — the copy's last durable epoch; other processes that open the copy while it is already open for writing **join** that epoch rather than mint their own, so a copy's several processes are never mistaken for a fork of it. When every writer has closed, the next open mints a fresh epoch, chained to the last. A change's origin copy and epoch, with its ordinal, form its identity (above); its clock time orders it. A copy's epochs form a **chain**, one open interval after another; only a file copied and written on two hosts (19.1) makes two epochs continue from one parent — a fork (below).
- **Version vector.** Each copy keeps, per origin copy, the latest epoch and change it has applied from that origin. A change from an epoch that continues the known one advances the entry. A slice for a receiver holds the changes above the receiver's vector.
- **Forks.** Two epochs that continue from the same epoch are a fork. The receiver keeps a vector entry for each branch (each counts toward the group limit), records a fork event in the audit series, and goes on merging both branches' changes, so neither is mistaken for one already seen. Two branches can allocate the same IDs (19.2): an entry created on both is merged as one only if nothing conflicts; otherwise the later one goes to the conflict list (19.5).
- **Persistence.** The copy number, the clock and the vector are stored in the database, and the vector advances only when the transaction that **applied or durably held** the changes commits (19.8): each such transaction journals its clock and vector advances with its commit, and reconciliation folds them into the copy's group record (14.21.1). A reopened copy remembers what it has seen. An epoch and the epoch it continues from are made durable with the **first** replicated change committed under it — journaled with that commit, not deferred to reconciliation — so a crash can neither orphan an epoch nor lose its parent; later changes attribute to their commit's epoch, so the epoch is not repeated on every change.
- **Clock readings.** Copies are not continuously connected, so they exchange no heartbeats. Instead, every sync handshake carries the sender's wall-clock reading and the clock offsets it has measured for other copies. The receiver records, for each copy, its estimated offset from the local clock with an error bound (the transit time can't be known), in a built-in **replication-clock time series**, and relays the estimates in its own handshakes. Every copy thus knows the estimated drift of the whole group, and governance can show which copy was off, by how much, and when.
- **Clocks are never adjusted** from these readings: the library sets no system clock, and changing clock times would change who won past conflicts.
- **Drift bound.** A configured bound limits how far ahead of the local clock a received change may be stamped. A change beyond it is still applied, since every copy must treat it alike to converge, but it is recorded as an audit event naming the copy and its offset, and the local hybrid clock moves at most to the local time plus the bound because of it. A fast copy still wins its own conflicts, visibly.

### 19.5 Merging concurrent changes

All copies end up identical, whatever order the syncs happen in. Each data model merges by its own rule, with clock times deciding between writes:

- **Documents and table rows** merge **path by path**: every leaf path of a document (a sequence of field IDs into nested objects), and every column of a row, keeps the write with the later clock time. Concurrent edits to different keys of one nested object both survive. Arrays are leaves: an array is replaced whole by the later write.
  - Writing an object at a path writes each leaf under it at the write's clock time, and removes, at that time, the leaves under the path that the new object lacks.
  - Removing a field or path leaves a tombstone for it at the remove's clock time, so an older write arriving later can't bring it back.
- **Clock index.** Each replicated store keeps the clock times in an ordered index of its own, keyed by entry and path, holding each path's latest clock time and whether it is a tombstone. Revisions are unchanged and local stores pay nothing. The index holds only the latest clocks; revision history keeps the values, not their past clocks.
- **Deletes** compare with writes like any write: a delete newer than every write to the entry removes it; a write newer than the delete revives the entry, with only the fields written after the delete.
- **Unique keys and primary keys.** When two copies insert rows with the same unique key, the row with the earlier clock time keeps the key. The other row is kept, with its key set aside, in a **per-store conflict list**, and a conflict event goes to the audit series (12.7). Nothing is lost silently; the application resolves listed conflicts.
- **Links** merge as an **add-wins observed-remove set**: every add of a link carries its identity (origin copy, epoch, ordinal — 19.4), and a remove lists the adds it observed and removes only those. A link added on one copy and removed concurrently on another therefore stays. A replicated link row keeps the identities of its live adds, usually one. Weight and time take the later write (by clock time, 19.4).
- **Vector entries** are replaced whole by the later write.
- **Time-series points** with the same series and timestamp merge by the collision rule of Section 10 (field by field, later clock time wins), and the replaced values go to the audit series.
- **Schemas** merge too: added columns and fields are united, drops are tombstones, and two incompatible changes to one column keep the change with the earlier clock time and record a conflict event. Data keeps reading through the merged schema (Section 9).

### 19.6 Tombstones

A replicated delete leaves a tombstone, so that an old change arriving late can't undo it. A copy purges a tombstone once **every member copy's version vector**, as last reported, covers the delete.

- **Reports travel.** A handshake carries every member's vector the sender knows, each with the time of its report, and the group's retirements (19.1). A receiver keeps the newest report per member, so in a chain of syncs (A with B, B with C) every copy learns every member's progress.
- **Bound.** Reports are at most the group limit squared vector entries (about 14 KB at the default limit of 32).
- A copy that stays offline keeps tombstones alive everywhere until it syncs or is retired (19.1).

### 19.7 Slices

- **Logical changes.** A slice carries changes in merge form, independent of the journal's layout: set or remove a path, delete an entry, add or remove a link, a time-series point, replace a vector, and the catalog objects and schema versions replicated stores need (14.21.5). Export derives them from committed transactions.
- **Signed by the sender.** Every message is signed with the sending copy's principal key (12.5). The private key stays in the application's keystore, found through a key reference in the copy's group record (12.3); it is never in the file. Messages carry a per-sender sequence number, so a replayed message changes nothing (14.21.4). A receiver refuses messages from unknown or retired principals, and messages whose signature fails, so slices are tamper-evident and every change is attributable. Keeping public changes confidential in transit is the transport's job (TLS, for example).

### 19.8 Encryption

- **Nonces across copies.** Every session that writes a copy draws its own salt, and subkeys are derived with it (12.1). Two copies sharing an enclave key therefore encrypt under different subkeys, and their nonces may repeat harmlessly. The nonce layout (14.2.5) does not change, and replicas need no subkeys of their own.
- **Sealed for the receiver.** A domain's changes are exported only while the domain is open on the sending copy, sealed in the slice under the domain's key, never in plaintext (12.8). The receiving copy needs the same domain key to apply them; until it has it, it holds them in the domain's held log (14.4.10).
- **Holding a change (journal path).** A process importing a slice is an ordinary writer on its own coordinator slot (5.9), not the baton holder, and the held log is shared state. So an imported change is journaled in the importer's slot as an **imported-change record** (a journal record kind, durable at once); at reconciliation the baton holder, through the apply hook, either **merges** it when the domain is open (its key is present) or **appends it to the domain's held log** (14.4.10) when it is not — the same deferral by which recovery holds a domained record it cannot yet decrypt (12.8). The importer never touches shared state.
- **When the vector advances.** The version vector (19.4) advances for an imported change once it is in the copy's possession — **merged or durably held** — advanced with the commit that records it. A re-sync therefore does not re-send a change already held, and when the key arrives the held log is **drained** (each held change merged through the apply hook, like a deferred record once its domain opens), needing no re-fetch. This is safe only because holding never silently drops a change (below).
- **Held-log bound.** The held log has a configured **per-domain bound**. On reaching it, importing that domain's sealed changes is **refused, fail-closed**: the vector is **not** advanced for a refused change (so the sender re-sends it later), and the refusal is an audit event (12.7) naming the domain. The log is thus bounded, no change is ever dropped, and the domain converges once its key is set and the held log drains. A key that never arrives bounds the held changes at the limit rather than growing without end.
- **Group-wide domains.** An enclave or joined store that holds a replicated store is a group object: its ID, kind and **key versions** replicate (a catalog-object change, 14.21.5 kind 8), never key material or key references. Each copy's operator sets that copy's own key reference for each version (14.3.4 field 17). A sealed change names the key version that sealed it.
- **Version identity (coordination-free).** A key version is named by a **64-bit version id** carrying the **copy number that rotated it** in its top 16 bits (the scheme of 19.2), with a per-copy counter below. The rotating copy mints the id in its own namespace, so two copies that rotate the same domain concurrently add **distinct** versions — `(A, k)` and `(B, k)` never collide — with no copy asking another, exactly as copy numbers (19.1) and object IDs (19.2) are allocated. A database that never replicates has 0 in the top bits, so its versions are the plain counter they always were. The sealed change names the full version id, so a receiver knows precisely which version's key it needs.
- **Rotation across the group.** Rotating a domain key on one copy is a replicated event that adds a version id from that copy's namespace. A copy that has no key reference for that version yet holds the changes sealed under it until its operator adds one. The **current version** a domain writes under (14.3.4 field 18) is a replicated value and merges by clock time (19.4, 19.5): after concurrent rotations one version is current group-wide, while every added version stays valid — changes sealed under a non-current version still decrypt once its key reference is set. Retirement is unchanged and set-based (12.2): a version id is retired once no page, record, held change, tag, sealed reference or keyed hash names it.
- **Carried domains.** Each copy declares, in its handshakes, the domains it carries: those it holds keys for, and those it relays without keys. A sender sends a copy only changes of the public domain and of the domains it carries. A copy that does not carry a domain neither holds nor relays it, so a small device carries only what it needs. A domain's changes reach every copy that carries it as long as a chain of carriers connects them.

### 19.9 Implementation status (#38 — deterministic convergence)

This records what the core implements today, against the design above. The goal of
#38 was the correctness invariant in 19.5 ("all copies end up identical, whatever
order the syncs happen in"); the prior code merged deltas by **arrival order**, so
concurrent writes to one `(store, entry)` could converge to different values
depending on import order.

**Implemented.**

- **Real HLC on export.** A copy's own replicated changes are stamped at commit
  from the maintained hybrid logical clock (`db->hlc`), each record in a
  transaction getting a **distinct sub-tick** (19.4 "stamped at commit"). Export
  carries that real clock, not the transaction counter / record sequence it used
  before.
- **Order-independent resolve on import.** Import compares an incoming delta's HLC
  against the target record's stored convergence clock and resolves
  deterministically, so the merged result is independent of the order deltas
  arrive — the 19.5 invariant, now enforced by a replay oracle
  (`test_convergence_order_independent`).
- **Per-class merge (19.5).** The merge class travels on the wire in the **high
  nibble of the op byte** (the "merge nibble"; the base `CDB_OP_*` in the low
  nibble), so a receiver converges correctly even without a local registration.
  A store's class may also be set with `cdb_db_crdt_set_store_merge`. Classes:
  - **LWW** (`CDB_CRDT_MERGE_LWW`, default): higher HLC wins, stable peer-id
    tiebreak on equal clocks.
  - **PN-counter** (`CDB_CRDT_MERGE_COUNTER`): concurrent increments **net** via
    per-peer P/N sums (`+100@A` and `+50@B` converge to `150` in either order) —
    never a last-write-wins fall-through that would silently drop one.
  - **AWORSet** (`CDB_CRDT_MERGE_AWORSET`): a link add wins over a concurrent
    older remove (add-wins), both orders.
  - **Commutative time series** (`CDB_CRDT_MERGE_TS`): duplicate `(origin, clock)`
    points dedup to a single application.
- **Both commit branches stamp.** The normal commit path and the baton-expiry
  replay path both advance the clock and stamp each record, so a multi-record
  transaction under replication never collapses to equal clocks and drops records
  on import (`test_baton_expiry_multirecord_survives`).
- **Untrusted delta validation.** Imported deltas are validated before use
  (`cdb_crdt_delta_validate`): the base op and merge nibble must be known, the
  payload length bounded (`CDB_CRDT_MAX_DELTA_LEN`, CWE-190), a non-empty payload
  non-NULL. A malformed delta is rejected fail-closed with no partial apply.

**Residuals (not yet implemented).**

- **Convergence state is in-memory and session-scoped.** The per-`(store,entry)`
  convergence clock, the per-peer PN-counter state, and the per-store class live
  in a bounded in-core table (no heap), exactly like the existing `db->hlc` and
  version vector — they are rebuilt per session and are **not yet persisted**
  across reopen. The on-disk format is unchanged, so old images open unaffected.
  Durable value codecs are provided (`cdb_crdt_hlc_encode` / `cdb_crdt_pn_encode`
  and their inverses) so a backward-compatible side store (the 19.5 "clock index"
  / a `marks_root`-style tagged keyspace) can be layered on without a format bump.
- **Record-level, not per-field.** Convergence is resolved at `(store, entry)`
  granularity (record-level HLC-LWW), not per leaf path. The per-path "clock
  index" of 19.5/19.6 is the next step; one merge class applies per record today.
- **Bounded tables.** The convergence and class tables are fixed-capacity; a
  workload exceeding the bound fails closed (`CDB_E_OUT_OF_BUDGET`) rather than
  silently diverging.

**Deferred (need a transport; still draft).**

- **CD3 — two-way vector-handshake codec wiring.** The handshake/slice codecs
  exist (19.7) but are not wired into an exchange protocol.
- **CD4 — automated P2P gossip, peer discovery and sockets.** No transport,
  discovery, or gossip is implemented; replication is driven by the embedding
  application calling export/import.

## Open questions (do not specify until answered)

From the second review of this section; each needs a design decision, not a patch:

- **Trust and IDs.** How a new replica's principal, public key and roles reach the other copies; which ID kinds carry the copy number (enclaves, joined stores and group objects are missing from 19.2); what happens to catalog objects two fork branches made with the same ID.
- **Layout details** (14.21): the member-report key (member, `0xFFFF`) collides with a legal copy number, and member reports are about 22 KB at the default limit, not 14 KB.

## Resolved questions

- **One clock (2026-12-24).** A replicated change takes **one** HLC time, assigned at **commit** and shared by the whole transaction (physical commit-ns + logical counter + copy-number tiebreak); the copy clock dominates every applied time, so the stamp is after every path's current time without a per-path read. **Identity is separate from order:** a change's identity is `(origin copy, epoch, ordinal)` with a **per-copy monotonic** ordinal assigned at write time — unique on its own, known before commit — while the HLC time only orders writes to the same path. The replication record carries identity; the commit assigns the time. Written into 19.4 (and the link OR-set identity in 19.5). This removes the record-before-stamp problem and the identity collision.
- **Key versions across copies (2026-12-24).** A key version is a **64-bit version id** with the **rotating copy's number in its top 16 bits** (the 19.2 scheme) and a per-copy counter below, so concurrent rotations of one group-wide domain add distinct versions with no coordination; a non-replicating database keeps 0 in the top bits and the plain counter. The **current version** (14.3.4 field 18) is a replicated value that merges by clock (19.4/19.5) — one wins group-wide, the others stay valid for decrypting their sealed changes. Retirement stays set-based. Written into 19.8. (19.2's list of copy-numbered ID kinds is extended to key versions when the trust-and-IDs question is settled.)

- **Epochs (2026-12-24).** An epoch belongs to a copy's **open-for-write interval**, not to a session: the first writer mints a random 8-byte epoch (parent = the copy's last durable epoch), concurrent processes **join** it (so a copy's several processes never self-fork), and the next open after all writers close mints a fresh one — epochs form a chain. A file copied and written on two hosts re-mints divergent epochs from one parent, which is how a fork is told from a copy's own processes. The epoch + parent are durable with the epoch's **first** change's commit (not at reconciliation), so a crash can't orphan it; changes attribute to their commit's epoch rather than repeating it. Written into 19.4 (Epochs, Persistence).

- **Held changes (2026-12-24).** An imported change is journaled in the importing process's own slot as an **imported-change record**; at reconciliation the baton holder merges it (domain open) or appends it to the domain's **held log** (14.4.10) — the recovery-deferral pattern (12.8). The version vector advances once a change is **merged or durably held**, so it is never re-sent and the held log drains (merged) when the key arrives. The held log has a **per-domain bound**; on overflow importing that domain's changes is **refused fail-closed** (vector not advanced → re-sent later; audit event), so it is bounded and never drops a change. Written into 19.8 and 19.4 (Persistence).

None of these resolutions lifts the 14.21 withdrawal — the remaining open questions still gate the byte layouts.
