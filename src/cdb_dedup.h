/* Deduplication index internals; the API is in combolite/cdb_dedup.h. */
#ifndef CDB_DEDUP_H
#define CDB_DEDUP_H

#include "combolite/cdb_dedup.h"
#include "cdb_db.h"
#include "cdb_link.h"

#define CDB_DEDUP_LINK_NAME "$dedup"

/* cdb_dedup_link with the source as a reference. */
cdb_status cdb_dedup_link_entry(cdb_db *db, cdb_ref source, const cdb_dedup_target *target);

/* The sweep for a caller that already holds the baton with a clean pager
 * (compaction). Leaves the pager clean: what it deletes is committed. On an
 * error the caller discards the uncommitted pages (finish_archive_op). */
cdb_status cdb_dedup_sweep_held(cdb_db *db, uint64_t *reclaimed_chunks);

#endif
