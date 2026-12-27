/* Content deduplication index, links and telemetry (spec 1.6, 6.3; ADR-0041).
 *
 * An index from content hash to the entry that holds the canonical copy, plus
 * links of the catalog link type "$dedup" from each duplicate to that entry.
 * The engine never rewrites or removes the duplicate itself: this records what
 * is shared, and the application decides what to do about it.
 *
 * The index is advisory. It lives in the B+tree at the catalog root's
 * dedup_root, which it shares with the blob index (cdb_blob.h): the two use
 * keys of different lengths, so neither sees the other's rows. Like the blob
 * index it is written straight to pages, not journaled, so rows become durable
 * at the next reconcile or close. A crash before that, or a reconcile while
 * another process has the database open, can lose recent rows: the cost is a
 * missed duplicate or a missing telemetry event, never content. Links are
 * ordinary transactional links.
 *
 * Public stores only: the index is not encrypted, so an entry of an enclave
 * store is refused with CDB_E_SECURITY. */
#ifndef COMBOLITE_CDB_DEDUP_PUBLIC_H
#define COMBOLITE_CDB_DEDUP_PUBLIC_H

#include <stddef.h>
#include <stdint.h>
#include "combolite/cdb_common.h"

#define CDB_DEDUP_KEY_LEN 32u

/* Minimum payload size for cryptographic chunk indexing.
 * Chunks smaller than 64 bytes cost more in B+tree index metadata (57 B) and
 * link records (24 B) than the payload saved; sub-64-byte repetitions are
 * compressed via page dictionary codecs (cdb_codec). */
#define CDB_DEDUP_MIN_CHUNK_BYTES 64u

/* Value stored in the dedup chunk index: 24 bytes, big-endian.
 * store_id (8), entry_id (8), raw_bytes (8). */
typedef struct cdb_dedup_target {
    uint64_t store_id;
    uint64_t entry_id;
    uint64_t raw_bytes;
} cdb_dedup_target;

/* One telemetry event. (ts, seq) is its key: a second event with the same pair
 * replaces the first. */
typedef struct cdb_dedup_event {
    int64_t ts;
    uint64_t seq;
    uint8_t hash[CDB_DEDUP_KEY_LEN];
    uint64_t raw_bytes;
    uint64_t bytes_saved;
    uint64_t source_store;
    uint64_t source_entry;
    uint64_t target_entry;
} cdb_dedup_event;

struct cdb_db;

/* Makes sure the "$dedup" link type exists; needed once per database before
 * cdb_dedup_link. A catalog change, so CDB_E_STATE inside a transaction, and
 * also if a link type of that name exists with other rules. */
cdb_status cdb_dedup_init(struct cdb_db *db);

/* Computes the canonical 32-byte content hash for data in the given domain:
 * - Public domain (domain_id == 0): SHA-256.
 * - Enclave domain (domain_id != 0): HMAC-SHA-256 keyed under enclave subkey. */
cdb_status cdb_dedup_compute_hash(struct cdb_db *db, uint64_t domain_id, const void *data, size_t len,
                                  uint8_t out_hash[CDB_DEDUP_KEY_LEN]);

/* Normalizes whitespace and line breaks in UTF-8 text for canonical deduplication:
 * - Trims leading and trailing whitespace (spaces, tabs, \r, \n).
 * - Converts all CRLF (\r\n) or lone \r into LF (\n).
 * - Collapses consecutive spaces/tabs into a single ASCII space ' '.
 * - Collapses more than two consecutive newlines into a double-newline paragraph break (\n\n).
 *
 * Parameters:
 *   in: input UTF-8 text buffer
 *   in_len: length of input text in bytes
 *   out: caller-allocated output buffer
 *   out_cap: capacity of out buffer in bytes
 *   out_len: receives length of normalized text in bytes
 *
 * Returns CDB_OK on success, or CDB_E_BUFFER_TOO_SMALL if out_cap is insufficient. */
cdb_status cdb_dedup_normalize_text(const char *in, size_t in_len,
                                    char *out, size_t out_cap, size_t *out_len);

/* Iterates over paragraphs or chunks delimited by double newlines (\n\n) or EOF.
 *
 * Parameters:
 *   text: input text buffer
 *   text_len: length of text in bytes
 *   cursor: in/out byte offset into text (start with *cursor = 0)
 *   chunk_start: receives byte offset of the paragraph within text
 *   chunk_len: receives raw length of the paragraph in bytes (trimmed of leading/trailing space)
 *
 * If no more non-empty paragraphs remain, *chunk_len is set to 0 and CDB_OK is returned. */
cdb_status cdb_dedup_next_paragraph(const char *text, size_t text_len,
                                    size_t *cursor, size_t *chunk_start, size_t *chunk_len);

/* Computes content hash of text with optional canonical whitespace normalization:
 * - If scratch is non-NULL and scratch_cap > 0, normalizes text into scratch before hashing.
 * - If min_bytes > 0 and effective length < min_bytes, sets *skipped = 1 and bypasses hashing.
 * - Otherwise, hashes via SHA-256 (domain 0) or HMAC-SHA-256 (enclave domain). */
cdb_status cdb_dedup_compute_hash_normalized(struct cdb_db *db, uint64_t domain_id,
                                             const char *text, size_t len,
                                             char *scratch, size_t scratch_cap,
                                             size_t min_bytes,
                                             uint8_t out_hash[CDB_DEDUP_KEY_LEN],
                                             size_t *out_norm_len, int *skipped);

/* Probes the dedup index for an existing identical content chunk:
 * - *found is 1 and target populated if present; 0 if absent. */
cdb_status cdb_dedup_lookup(struct cdb_db *db, const uint8_t hash[CDB_DEDUP_KEY_LEN],
                            cdb_dedup_target *target, int *found);

/* Records target as the canonical copy for hash, replacing any earlier one.
 * CDB_E_SECURITY if the target is in an enclave store. */
cdb_status cdb_dedup_register(struct cdb_db *db, const uint8_t hash[CDB_DEDUP_KEY_LEN],
                              const cdb_dedup_target *target);

/* Links a duplicate to its canonical copy. Inside a transaction, after
 * cdb_dedup_init (CDB_E_STATE otherwise). CDB_E_EXISTS if already linked,
 * CDB_E_NOT_FOUND if either entry is gone, CDB_E_INVALID_ARG for a self-link. */
cdb_status cdb_dedup_link(struct cdb_db *db, uint64_t src_store, uint64_t src_entry,
                          uint64_t tgt_store, uint64_t tgt_entry);

/* Records a telemetry event. CDB_E_SECURITY if its source is in an enclave store. */
cdb_status cdb_dedup_log_event(struct cdb_db *db, const cdb_dedup_event *ev);

/* Reads events with from_ts <= ts < to_ts, in (ts, seq) order, at most max. */
cdb_status cdb_dedup_query_events(struct cdb_db *db, int64_t from_ts, int64_t to_ts,
                                  cdb_dedup_event *events, size_t max, size_t *count);

/* Removes every index row whose canonical entry has no live "$dedup" link into
 * it, and commits. Entries themselves are untouched. cdb_db_compact does this
 * too. Not inside a transaction; CDB_E_BUSY if another process holds the baton. */
cdb_status cdb_dedup_sweep(struct cdb_db *db, uint64_t *reclaimed_chunks);

#endif
