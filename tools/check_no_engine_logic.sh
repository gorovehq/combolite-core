#!/usr/bin/env bash
# ADR-0017 F0 no-engine-logic gate (fail-closed).
#
# The facade src/cdb_db_facade.c must stay a THIN pass-through: allocation,
# arg-mapping, and calls into the EXISTING engine entry points only. It must NOT
# grow a parallel engine path.
#
# F1 (ADR-0018) adds the compiled-query pass-throughs: the facade now drives
# cdb_compile_query + cdb_exec_open/next/close (and names the cdb_exec_row /
# cdb_exec_cursor / cdb_eval_param types to marshal them).
# F2 (ADR-0039) adds the authoring pass-throughs: cdb_compile_proc +
# cdb_proc_vm_init/exec (run a CMBQL write/DDL statement) and the two typed-create
# primitives cdb_table_create / cdb_vec_create (the table/vector shapes that have
# no CMBQL grammar). The gate stays STRENGTHENED, not weakened: these move from
# blanket-forbidden to an explicit allow-list (and the positive required-presence
# list), while every real engine operation stays forbidden - the bundled
# cdb_db_query entry, the evaluation functions, the exec helpers, the generic
# cdb_db_create_store( (CREATE STORE goes through the compiled proc, not a direct
# call), cdb_table_insert (DML goes through the proc), and the blob / crdt /
# reconcile / trigger / rotate / raw-attach surface.
# #203 (ADR-0049) adds the enclave AUTHORING primitives (cdb_db_create_enclave /
# _open_enclave / _create_store_in_enclave): id-returning typed-create primitives
# with no clean CMBQL grammar, the same category as table/vector create - allowed,
# while the rest of the enclave surface (rotate / drop / raw attach) stays
# forbidden. Mirrored in tests/test_facade_opaque.c.
set -euo pipefail
IFS=$'\n\t'

root="$(cd "$(dirname "$0")/.." && pwd)"
facade="$root/src/cdb_db_facade.c"

if [[ ! -f "$facade" ]]; then
  echo "no-engine-logic FAIL: facade not found: $facade" >&2
  exit 1
fi

forbidden=(
  # The bundled text-query entry: the facade drives the primitives instead.
  'cdb_db_query'
  # Evaluation functions (the cdb_eval_param TYPE is allowed; these are not).
  'cdb_eval_expr' 'cdb_eval_predicate' 'cdb_eval_compare' 'cdb_eval_resolve'
  'cdb_eval_ctx_' 'cdb_eval_make_' 'cdb_eval_is_'
  # Non-primitive exec helpers (the cdb_exec_row/_cursor TYPES are allowed).
  'cdb_exec_set_mock_scan' 'cdb_exec_row_get_field' 'cdb_exec_row_copy'
  # Table/vector DML stays forbidden: writes go through the compiled proc path
  # (cdb_conn_exec), never a direct engine insert.
  'cdb_table_insert'
  # Data-mutation / schema / blob / crdt / reconcile / trigger surface.
  # NOTE: the GENERIC cdb_db_create_store( stays forbidden - CREATE STORE goes
  # through the compiled proc, not a direct call; only typed table/vector create
  # (no CMBQL grammar) and, since #203/ADR-0049, the enclave authoring primitives
  # (cdb_db_create_enclave / _open_enclave / _create_store_in_enclave - id-return
  # and no clean CMBQL grammar, same category) are the allowed primitives. The
  # trailing '(' distinguishes the generic create from cdb_db_create_store_in_enclave.
  'cdb_db_create_store(' 'cdb_db_add_schema' 'cdb_db_blob_'
  'cdb_open_enclave' 'cdb_db_rotate_' 'cdb_db_enclave_attach' 'cdb_db_drop_enclave'
  'cdb_db_trigger_' 'cdb_db_crdt_' 'cdb_db_reconcile'
  'cdb_db_compact' 'cdb_db_scrub' 'cdb_tx_put'
)

fail=0
for tok in "${forbidden[@]}"; do
  if grep -qF "$tok" "$facade"; then
    echo "no-engine-logic FAIL: forbidden engine symbol present: $tok" >&2
    fail=1
  fi
done

# Positive: it DOES drive the allowed pass-through entry points - F0, the F1
# compiled-query primitives (compile text + open/next/close the cursor), and the
# F2 authoring primitives (compile + run a proc; typed table/vector create).
for tok in 'cdb_db_open' 'cdb_db_close' 'cdb_tx_begin' 'cdb_tx_commit' 'cdb_tx_abort' \
           'cdb_compile_query' 'cdb_exec_open' 'cdb_exec_next' 'cdb_exec_close' \
           'cdb_compile_proc' 'cdb_proc_vm_init' 'cdb_proc_exec' 'cdb_table_create' \
           'cdb_vec_create'; do
  if ! grep -qF "$tok" "$facade"; then
    echo "no-engine-logic FAIL: expected pass-through missing: $tok" >&2
    fail=1
  fi
done

if [[ "$fail" -ne 0 ]]; then
  exit 1
fi
echo "no-engine-logic OK: $facade"
