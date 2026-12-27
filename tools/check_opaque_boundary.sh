#!/usr/bin/env bash
# ADR-0017 F0 opaque-boundary gate (fail-closed).
#
# The PUBLIC consumer header include/combolite/cdb_db.h is the strict, versioned
# ABI external consumers pin. It MUST include only other public combolite/
# headers (never a private src/ engine header) and MUST NOT name any private
# engine type, so the internal layout stays free to evolve. This greps the
# header and exits non-zero on any violation. Mirrored in-process by
# tests/test_facade_opaque.c; both are the committed, deterministic teeth.
set -euo pipefail
IFS=$'\n\t'

root="$(cd "$(dirname "$0")/.." && pwd)"
header="$root/include/combolite/cdb_db.h"

fail=0
report() {
  echo "opaque-boundary FAIL: $1" >&2
  fail=1
}

if [[ ! -f "$header" ]]; then
  echo "opaque-boundary FAIL: public header not found: $header" >&2
  exit 1
fi

# 1. Every #include must use the public combolite/ prefix. Any other quoted
#    include (a bare private engine header, or a src/ path) is a violation.
while IFS= read -r line; do
  inc="${line#*\"}"
  inc="${inc%%\"*}"
  if [[ "$inc" != combolite/* ]]; then
    report "non-public include: $line"
  fi
done < <(grep -E '^[[:space:]]*#[[:space:]]*include[[:space:]]*"' "$header" || true)

# 2. No private engine type token may appear anywhere in the public header
#    (code OR prose) -- keeping the prose clean too makes the gate unambiguous.
#    The F1 query surface (ADR-0018) adds opaque cdb_query + public cdb_query_error
#    + typed column accessors, but MUST NOT name the internal row/cursor/compile/
#    param types it wraps - those stay in the facade .c.
#    The F2 authoring surface (ADR-0039) adds public mirror config structs
#    (cdb_conn_table_def / cdb_conn_column / cdb_conn_vec_config) + cdb_conn_exec,
#    but MUST NOT name the internal table/vector definition or the proc/compile
#    machinery they stand in for - those stay in the facade .c.
for tok in 'struct cdb_db ' 'struct cdb_db;' 'cdb_db_config' 'cdb_pager_config' \
           'cdb_db_struct_size' 'cdb_header' 'cdb_durability ' \
           'cdb_exec_row' 'cdb_exec_cursor' 'cdb_exec_field' 'cdb_compile_error' \
           'cdb_eval_param' 'cdb_table_def' 'cdb_table_column' 'cdb_vec_config' \
           'cdb_proc_vm' 'cdb_proc_exec' 'cdb_compile_proc'; do
  if grep -qF "$tok" "$header"; then
    report "private engine token present: $tok"
  fi
done

if [[ "$fail" -ne 0 ]]; then
  exit 1
fi
echo "opaque-boundary OK: $header"
