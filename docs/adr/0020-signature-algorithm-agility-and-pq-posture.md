# 20. Signature-algorithm agility and the post-quantum posture

Date: 2026-12-15

## Status

Proposed (human review)

Security-relevant on-disk format change (identity, audit, revision and document
signatures); requires a security-focused review. Builds on ADR-0019 (AES Key
Wrap) and should land after it. This is **Phase 0** of the project's
post-quantum response; Phase 1 (a hybrid post-quantum signature) is gated and
deferred — see Consequences.

## Context

The owner asked that the project "support and by default enable post-quantum
encryption, strongest available." An honest audit of the crypto surface
(`src/cdb_crypto.c`) separates the request into two very different problems:

- **At-rest encryption is already post-quantum-safe.** The engine encrypts with
  AES-256-GCM and ChaCha20-Poly1305 (AEAD), wraps enclave keys with AES Key Wrap
  (ADR-0019), and hashes with SHA-256. Grover's algorithm only halves symmetric
  security, so AES-256 retains 128-bit strength — these are already the strongest
  available symmetric primitives. Nothing to add; the only gap was that an
  operator could supply a master key yet leave the AEAD flag unset.
- **Signatures are the quantum-vulnerable surface.** Audit-chain events, signed
  revisions and signed document revisions are authenticated with **ECDSA P-256**
  (`cdb_identity_*`), which Shor's algorithm breaks. This is an authentication /
  non-repudiation exposure, not an encryption one.

The approved cryptography dependency is **mbedTLS 3.6.5**, which ships **no**
post-quantum primitive (ML-KEM/ML-DSA/SLH-DSA arrive in TF-PSA-Crypto / mbedTLS
4.x and are still maturing). A post-quantum signature today would require adding
**liboqs** — a new dependency OQS itself labels not production-hardened — which
collides with the project's clean-room, dependency-minimalism and
no-unvetted-crypto tenets, and whose signatures (ML-DSA-65 ≈ 3.3 KB, ML-DSA-87 ≈
4.6 KB, SLH-DSA 7–50 KB) blow up per-event size against the no-heap-in-core /
microcontroller / efficiency floor. NIST/IETF transition guidance is also
**hybrid** (classical + PQ), not PQ-only, because the PQ schemes are young.

The blocker to *any* later migration is that the on-disk signature was a bare,
fixed 64-byte ECDSA `r‖s` with **no algorithm identifier** — the format could not
express a second primitive.

## Decision

Phase 0 — make the crypto **agile** and default the encryption, with **no new
dependency**:

1. **Tagged, self-describing signatures.** A persisted signature becomes
   `[sig_alg:1][body]`. `cdb_sig_alg` is a one-byte enum (lowercase, like the
   AEAD identifiers): `CDB_SIG_ALG_ECDSA_P256_SHA256 = 1` (64-byte body) is the
   only value defined; 2+ are reserved for a hybrid scheme. `cdb_identity` gains
   a `sig_alg` field recording its key's algorithm. `cdb_identity_sign[_env]`
   emit the tagged blob and report its length; `cdb_identity_verify` takes the
   blob + length, reads the tag, validates the body length against it, and
   **fails closed** (`CDB_E_CORRUPT`) on an unknown tag or a mismatched length.
   A new `cdb_sig_blob_size(alg)` lets a format whose signature length is not
   stored (the document trailer) reserve and carve agnostically.

2. **Hard cutover (pre-1.0).** The tagged layout is the single canonical form;
   validators reject the old bare-64 trailer. The database is 0.1.0 with no
   shipped enclave/M27 store, so no stored format is migrated.

3. **Strongest-by-default at-rest encryption.** When a master key is present but
   no AEAD algorithm was selected, the database defaults to **AES-256-GCM** rather
   than persisting plaintext. An explicit choice is never overridden; a keyless
   open stays plaintext (encryption cannot be forced on without a key in an
   embeddable, caller-owned-memory engine).

## Alternatives considered

- **Add liboqs now and sign with ML-DSA-87 (PQ-only), by default.** Rejected:
  new unvetted dependency (tenet violation), against hybrid best practice, and a
  70×+ signature-size blow-up per audit event against the MCU/no-heap/efficiency
  floor. Revisit as a gated decision in Phase 1.
- **Version-gated dual-read of the old bare-64 trailer.** Rejected for pre-1.0:
  carries legacy-read code and violates the one-canonical-form principle; a hard
  cutover is clean with no shipped format to protect.
- **Document-only (declare the symmetric layer PQ-safe, defer the tag).**
  Rejected: leaves the format unable to express any future primitive, so the
  real migration stays blocked.

## Consequences

- The at-rest layer is documented and defaulted as post-quantum-safe; no new
  dependency; the signature format can now accept a new primitive without a
  format break.
- Signature trailers grow by one byte (64→65); audit (4096-byte value buffer)
  and commit (+72-byte trailer) buffers already accommodate it; the document
  trailer reserve tracks `cdb_sig_blob_size`.
- **Phase 1 (gated, deferred).** When mbedTLS 4.x / TF-PSA-Crypto ships ML-DSA
  **or** the owner approves liboqs, add a **hybrid ECDSA‖ML-DSA** algorithm
  behind a new tag — opt-in first, default after soak. Tracked in `docs/BACKLOG.md`.
- The document read path derives the signature length from the **active
  identity's** algorithm (consistent with the existing active-identity verify
  assumption); a store signed under one algorithm and read under an identity of
  another would mis-carve. Acceptable while one algorithm exists; Phase 1 will
  length-prefix or header-tag the document trailer.
