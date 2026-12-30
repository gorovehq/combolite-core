# 43. Publish the host-file fd with a release store (fix the slot-table data race)

- **Status:** Proposed (human review)
- **Date:** 2026-12-30
- **Fixes:** combolite-core#191 (`bug(concurrent): heartbeat_worker SIGSEGVs when multiple
  in-process host envs do writes`). Found consuming the F2 write path from the Larder Rust
  embedder; reproduced here under ThreadSanitizer.
- **Profile:** concurrent only (`CDB_CONCURRENT=ON`); the embeddable default is
  single-threaded and unaffected. No spec change; no ABI change.

## Context

`cdb_hostenv` keeps a small, fixed table of file slots (`he->used[i]` + `he->files[i]`)
that is **shared across the threads of one process** and reused as files are opened and
closed. A database's background heartbeat responder thread opens files (its
`respond_handover` → `cdb_db_reconcile` → `rotate_journal` → `new_journal` → `env_open`
path) at the same time an application thread opens files, so the slot table is a genuine
cross-thread, lock-free structure.

The slot protocol is designed to be atomic: `claim_slot` CAS/loads `used[i]` with
acquire/acq-rel ordering and reads `files[i].fd` with `__atomic_load(ACQUIRE)`, and
`hf_close` clears the fd with `__atomic_store(RELEASE)`. **One write broke the pattern:**
`cdb_hostfile_open` published the freshly-opened descriptor with a *plain* store
(`hf->fd = open(...)`).

On slot **reuse**, a reader that had latched a stale `SLOT_OPENED` could read `files[i].fd`
with an acquire load while another thread (e.g. the heartbeat responder) was reopening that
slot and writing `fd` plainly — a data race with no happens-before. In the real build the
torn/bogus fd led to a SIGSEGV on the heartbeat path; ThreadSanitizer flags it directly
(`cdb_hostfile_open` write vs `claim_slot` atomic read on the shared `cdb_hostenv`).

## Decision

Open into a local `int fd`, validate it locally, then publish it to the shared field with a
release store that pairs with the existing acquire readers:

```c
int fd;
do { fd = open(path, oflags, S_IRUSR | S_IWUSR); } while (fd < 0 && errno == EINTR);
if (fd < 0) { ...typed error...; }        /* nothing published on failure */
hf->flags = flags;
__atomic_store_n(&hf->fd, fd, __ATOMIC_RELEASE);
```

This makes every cross-thread access to `he->files[i].fd` consistently atomic:
`__atomic_store(RELEASE)` on open and close, `__atomic_load(ACQUIRE)` in `claim_slot`. The
owner-thread I/O ops (`pread`/`pwrite`/`fsync`/`fstat`/`ftruncate`) keep their plain reads:
they run only on a slot the owner holds open, never concurrently with another thread's write
to that slot, so they do not race.

### Alternatives considered

- **Make all `hf->fd` accesses atomic.** Rejected: the hot per-I/O reads are single-owner
  and not raced; atomics there would be noise against the Speed tenet for no correctness gain.
- **Lock the slot table.** Rejected: defeats the lock-free read-mostly design (ADR-0010,
  Speed tenet). The protocol is already correct apart from this one non-atomic publish.

## Consequences

- The `#191` SIGSEGV is removed; the lock-free slot reuse is now data-race-free.
- Pure win on the three tenets: no heap, no new dependency, no added locking, one release
  store on the open path only.

## Verification (red → green replay)

The existing concurrency tests exercise the exact pattern and are the regression oracle under
ThreadSanitizer (`CDB_CONCURRENT=ON`, `-fsanitize=thread`):

- `test_threads::test_open_files_from_threads` — 4 threads sharing one `cdb_hostenv`, each
  opening/closing 3000 files (forces slot claim/reuse).
- `test_coord::test_host_responder_hands_over` — drives the heartbeat responder into
  `reconcile` → `he_open` concurrently with an application-thread reconcile (the #191 path).

Replayed deterministically: **pre-fix both go red** (TSan data race on the shared host env);
**post-fix the full TSan suite is 194/194 with zero warnings**, and the standard ASan+UBSan
gate (`core-cpu-debug`) is 195/195.

## Owed gate (follow-up)

This race is caught only under ThreadSanitizer, which is **not yet a standing CI gate** for
the core (the ADR-0010 async/TSan gate is on the "owes-a-gate" backlog; cf. the serve TSan
gap). A `CDB_CONCURRENT=ON` + TSan job running `test_threads`/`test_coord` would make this
fix regression-proof. Tracked as the durable follow-up to #191.
