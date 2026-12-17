# 22. KEK envelope for enclave key wrapping (M27 G4)

Date: 2026-12-17

## Status

Proposed (human review)

Implements spec 12.3, 12.4 and 14.3.4 (G4). Builds on ADR-0019 (deterministic
AES Key Wrap — the key-wrap primitive) and ADR-0021 (enclave directory records
and per-enclave catalog).

## Context

ADR-0021 landed the M27 enclave as a persistent catalog object, but open still
resolved a **bare provider URI** for the enclave key: `open_enclave` called
`cdb_crypto_resolve_key(rec.key_ref, …)` and the key provider handed back the raw
32-byte enclave key in the clear. The directory record therefore persisted only a
key *reference*; the master key played no part in protecting an enclave key at
rest, and ADR-0019's wrap/unwrap primitive was unused on the open path. Closing
that gap — the **G4** slice — was the last outstanding M27 security item.

The faithful spec-14.3.4 reading ("each key reference addresses that version's
key, wrapped under the master key, in the external keystore") was weighed and
rejected: it would reshape the public key-provider ABI (32-byte → variable/wrapped
return) and push wrapping into the operator's keystore. The project chose instead
to have the **engine** wrap the enclave key and persist the wrapped blob in the
record (provider ABI unchanged, open is provider-free, the record alone cannot
yield the key).

Wrapping each enclave key **directly** under the master key, however, makes a
master-key rotation an O(N) operation that must re-wrap every enclave's persisted
blob — including enclaves that are not currently open — or silently strand them.
There is no enclave enumeration, and a partial rotation is a data-loss footgun.
That cost is a design smell: the standard fix is a key hierarchy.

## Decision

Adopt a **key-encryption-key (KEK) envelope** (the KMS / LUKS-keyslot pattern):

- A database that has enclaves holds one **random per-database KEK**.
- **Enclave keys are wrapped under the KEK** (AES-KW, ADR-0019) and the 40-byte
  blob is persisted in the directory record — field 17's current-version object
  gains sub-field 3, the wrapped key (14.3.4).
- The **KEK is wrapped under the master key** and persisted **once**, as a catalog
  body singleton, key `0B` (14.3.3).
- **Open:** unwrap the KEK under the master key (once per session, cached in
  memory), then unwrap the enclave key under the KEK. No key-provider round-trip.
- **Create:** the KEK is provisioned lazily on the first enclave — random, wrapped
  under the master key, verified to round-trip, and persisted as its own catalog
  commit before the enclave is written. An orphan KEK (if the enclave create then
  fails) is harmless; the next enclave reuses it.
- **Master-key rotation:** re-wrap **only the KEK** under the new master key and
  rewrite the single `0B` singleton — O(1), enclave records untouched, which is
  exactly spec 12.4's "cheap and immediate". The rotation derives the new
  integrity key into a temp first, so the only step after the durable KEK re-wrap
  is an in-memory swap that cannot fail. Operators follow a dual-valid master-key
  window (old key accepted until the re-wrap is confirmed durable), so a crash
  mid-rotation never strands an enclave.

Everything fails closed (`CDB_E_SECURITY`, no key bytes emitted) on a bad ICV,
wrong master key, or a missing KEK where one is required. `decode_enclave`
requires the wrapped key for the current version; a record lacking it is corrupt.

## Consequences

- Enclave keys are protected at rest under the master key (defense in depth) and
  open no longer calls the key provider; the `key_ref` is kept for provenance
  (12.6) only.
- Master-key rotation is O(1) regardless of enclave count; no enclave enumeration
  is needed and there is no stranded-closed-enclave footgun. The earlier
  per-enclave verify loop in `rotate_master_key` is replaced by one KEK re-wrap.
- Security is equivalent to direct master-key wrapping: the KEK is in cleartext in
  memory only after being unwrapped under the master key; at rest it is always
  master-wrapped. Compromise of the KEK equals compromise of the master key, as
  with any envelope scheme.
- **On-disk format (pre-1.0, no migration):** adds catalog key `0B` and field-17
  sub-field 3. Records written before G4 do not carry the wrapped key and are
  rejected as corrupt on open; acceptable pre-1.0 (nothing persisted enclaves with
  the ADR-0021 directory before this).
- New catalog API: `cdb_catalog_put_wrapped_kek` / `cdb_catalog_get_wrapped_kek`.
  New `cdb_db` state: `kek` / `has_kek`, loaded on first enclave use.
- Deferred (unchanged by this ADR): enclave-key **rotation** persistence (appending
  a key version to field 17 with its own KEK-wrapped blob) remains in-memory-only,
  as it was under ADR-0021; it is the next enclave-rotation slice.

## Alternatives considered

- **Direct master-key wrap, re-wrap-all on rotation.** Correct but O(N), needs
  enclave enumeration and a second write-sequence crash sweep, and risks stranding
  closed enclaves on a partial rotation. Rejected: the KEK removes the problem
  instead of managing it.
- **Spec-literal external keystore (provider returns the wrapped key).** Reshapes
  the public key-provider ABI and relocates wrapping into the operator's keystore.
  Rejected (see Context).
- **Lazy per-blob re-wrap with master-key epochs**, or a **background re-wrap
  pass** (mirroring 12.4 page re-encryption). Both need master-key history
  retention or a staleness marker plus open-path handling of not-yet-re-wrapped
  blobs — more persistent state than the KEK, for no benefit over an O(1) rotation.
