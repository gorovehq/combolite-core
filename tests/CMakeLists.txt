# Unity is third-party code: built without the project's strict warnings.
if(NOT TARGET unity)
  if(EXISTS ${PROJECT_SOURCE_DIR}/third-party/unity/src/unity.c)
    add_library(unity STATIC ${PROJECT_SOURCE_DIR}/third-party/unity/src/unity.c)
    target_include_directories(unity PUBLIC ${PROJECT_SOURCE_DIR}/third-party/unity/src)
    target_compile_definitions(unity PUBLIC UNITY_INCLUDE_DOUBLE UNITY_SUPPORT_64)
    if(CDB_SANITIZE)
      target_compile_options(unity PRIVATE ${CDB_SANITIZER_FLAGS})
    endif()
  endif()
endif()

# Test-only support code: kept out of the production library.
add_library(combolite_testing STATIC
  ${PROJECT_SOURCE_DIR}/src/cdb_faultdev.c
  ${PROJECT_SOURCE_DIR}/src/cdb_faultenv.c
  ${PROJECT_SOURCE_DIR}/src/cdb_fakeaccel.c)
target_include_directories(combolite_testing PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(combolite_testing PUBLIC combolite)
target_compile_options(combolite_testing PRIVATE ${CDB_WARNINGS})

# Unified test framework integration (combolite-tests)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../combolite-tests/cmake/ComboliteTesting.cmake)
  list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/../../combolite-tests/cmake)
  include(ComboliteTesting)
endif()

# Core test registration function: prefixes test names with submodule name and sets labels
function(cdb_add_test name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "SUBMODULE;LABEL" "LIBS;PROPERTIES;ENVIRONMENT")
  if(NOT ARG_SUBMODULE)
    set(ARG_SUBMODULE "combolite-core")
  endif()
  if(NOT TARGET ${name})
    add_executable(${name} ${name}.c)
    target_link_libraries(${name} PRIVATE combolite combolite_testing unity ${ARG_LIBS})
    target_compile_definitions(${name} PRIVATE CDB_TEST_TMPDIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_compile_options(${name} PRIVATE ${CDB_WARNINGS})
  endif()
  set(full_name "${ARG_SUBMODULE}:${name}")
  add_test(NAME "${full_name}" COMMAND ${name})
  set_tests_properties("${full_name}" PROPERTIES LABELS "${ARG_SUBMODULE}")
  if(ARG_PROPERTIES)
    set_tests_properties("${full_name}" PROPERTIES ${ARG_PROPERTIES})
  endif()
  if(ARG_ENVIRONMENT)
    set_property(TEST "${full_name}" PROPERTY ENVIRONMENT ${ARG_ENVIRONMENT})
  endif()
endfunction()

cdb_add_test(test_crc32c)
cdb_add_test(test_varint)
cdb_add_test(test_endian)
cdb_add_test(test_value)
cdb_add_test(test_cdb_value_vector_overflow)
cdb_add_test(test_hostfile)
cdb_add_test(test_faultdev)
cdb_add_test(test_header)
cdb_add_test(test_page)
cdb_add_test(test_pager)
cdb_add_test(test_zoned_resolution_C1)
cdb_add_test(test_zoned_alloc_C2)
cdb_add_test(test_store_page_size_C3)
cdb_add_test(test_faultenv)
cdb_add_test(test_journal)
cdb_add_test(test_journal_compress_75)
cdb_add_test(test_coord)
cdb_add_test(test_coord_ranges_c1)
cdb_add_test(test_coord_primary_election_c3)
cdb_add_test(test_coord_dynamic_slots_67)
cdb_add_test(test_coord_bounded_wait_f42)
cdb_add_test(test_coord_measured_estimate_f67)
cdb_add_test(test_coord_writeset_ring_f60)
cdb_add_test(test_coord_writeset_ring_cov_f60)
cdb_add_test(test_coord_writeset_ring_e2e_f60)
cdb_add_test(test_coord_contention_collision_f60)
cdb_add_test(test_coord_races)
cdb_add_test(test_coord_contention_close_f60)
cdb_add_test(test_coord_contention_fallback_f60)
cdb_add_test(test_multiwriter_open)
cdb_add_test(test_create_race)
cdb_add_test(test_db)
cdb_add_test(test_db2_cov)
cdb_add_test(test_db_fault)
cdb_add_test(test_key)
# ADR-0009 S1: order-preserving index key for DECIMAL (arbitrary precision)
cdb_add_test(test_key_decimal_S1)
cdb_add_test(test_key_array_object_S2)
cdb_add_test(test_key_vector_S3)
cdb_add_test(test_key_collation_S4)
cdb_add_test(test_index)
cdb_add_test(test_catalog)
cdb_add_test(test_doc)
cdb_add_test(test_doc_cov)
cdb_add_test(test_bigdoc)
cdb_add_test(test_link)
cdb_add_test(test_schema)
cdb_add_test(test_fts)
cdb_add_test(test_vec)
cdb_add_test(test_vec_cov)
cdb_add_test(test_accel)
cdb_add_test(test_graph)
cdb_add_test(test_tsbits)
cdb_add_test(test_tsblock)

# Benchmarks: built with the tests, run by hand (not part of ctest).
function(cdb_add_bench name)
  add_executable(${name} ${name}.c)
  target_link_libraries(${name} PRIVATE combolite)
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_options(${name} PRIVATE ${CDB_WARNINGS})
endfunction()

cdb_add_bench(bench_graph)
cdb_add_test(test_ts)
cdb_add_test(test_ts_cov)
cdb_add_test(test_ts_downsample_decimal)
cdb_add_test(test_ts_robustness)
cdb_add_test(test_ts_enum)
# --- #63: ts audit-series emit-unattributed + retention-trim-on-write ---
cdb_add_test(test_ts_audit_unattributed_63)
cdb_add_test(test_ts_retention_on_write_63)
cdb_add_test(test_decimal_agg)

# --- ADR-0014 M1 / ADR-0015: metrics-spine Cost engine model (cdb_metrics) ---
cdb_add_test(test_cdb_metrics)
# Chaos red->green (AC8): builds a dedicated -DCDB_METRICS_CHAOS=ON variant and
# asserts test_cdb_metrics then FAILS (OFF it passes, above). Hermetic, own temp dir.
add_test(NAME "combolite-core:test_cdb_metrics_chaos"
  COMMAND ${CMAKE_COMMAND} -E env
    "CDB_METRICS_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "bash" "${PROJECT_SOURCE_DIR}/tests/test_cdb_metrics_chaos.sh")
set_tests_properties("combolite-core:test_cdb_metrics_chaos" PROPERTIES
  LABELS "combolite-core" TIMEOUT 900)

cdb_add_test(test_nib)
cdb_add_test(test_table)
cdb_add_test(test_table_cov)
cdb_add_test(test_table_datamodel_f40)
cdb_add_test(test_table_atomic_create_65)
cdb_add_test(test_link_live_filter_f40)
cdb_add_test(test_doc_principal_sig_f40)
cdb_add_test(test_math_mat_det_cap_f40)
cdb_add_test(test_math_mat_det_general)
cdb_add_test(test_math_overflow)
cdb_add_test(test_codec)
cdb_add_test(test_cdb_codec_dict)
cdb_add_test(test_colenc)
cdb_add_test(test_rowgroup)
cdb_add_test(test_coltable)
cdb_add_test(test_threads)
# #204: a failed cdb_db_close must still join the responder thread. The error
# exit intentionally leaves the db half-closed (orthogonal pre-existing leaks),
# so leak detection is off here; UAF/SEGV detection stays on.
cdb_add_test(test_db_close_leak_204 ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
cdb_add_test(test_query)
cdb_add_test(test_query_cov)
cdb_add_test(test_wire_writer_edge)
cdb_add_test(test_eval)
cdb_add_test(test_eval_edge)
cdb_add_test(test_math)
cdb_add_test(test_math_edge)
cdb_add_test(test_exec)
cdb_add_test(test_agg_extended)
cdb_add_test(test_exec_cov)
cdb_add_test(test_exec_window_asof)
cdb_add_test(test_exec_capacity)
cdb_add_test(test_compiler_fieldnames)
cdb_add_test(test_exec_live)
cdb_add_test(test_exec_live_cursors_f52)
cdb_add_test(test_exec_operators_wire)
cdb_add_test(test_exec_textsearch_live)
cdb_add_test(test_exec_vecsearch_live)
cdb_add_test(test_exec_traverse_live)
cdb_add_test(test_exec_hybrid_live)
cdb_add_test(test_query_matrix)
cdb_add_test(test_eval_expr)
cdb_add_test(test_eval_cov)
cdb_add_test(test_math_fn_cov)
cdb_add_test(test_proc)
cdb_add_test(test_proc_cov)
cdb_add_test(test_savepoint)
cdb_add_test(test_savepoint_nonjournaled_67)
cdb_add_test(test_enclave_tx)
cdb_add_test(test_lexer)
cdb_add_test(test_lexer_coverage)
cdb_add_test(test_compiler)
cdb_add_test(test_compile_buffer)
cdb_add_test(test_flux_sql_parity)
cdb_add_test(test_compile_reject)
cdb_add_test(test_compiler_golden)
cdb_add_test(test_compile_coverage)
cdb_add_test(test_compile_robustness)
cdb_add_test(test_cdb_compiler_depth)
cdb_add_test(test_trigger)
cdb_add_test(test_tx_cross_store)
cdb_add_test(test_crypto)
cdb_add_test(test_crypto_kat)
cdb_add_test(test_crypto_edge)
cdb_add_test(test_security)
cdb_add_test(test_blob)
cdb_add_test(test_enclave_store)
cdb_add_test(test_table_enclave)
cdb_add_test(test_link_enclave)
cdb_add_test(test_link_optionb)
cdb_add_test(test_vec_enclave)
cdb_add_test(test_ts_enclave)
cdb_add_test(test_overflow_enclave)
cdb_add_test(test_blob_dedup)
cdb_add_test(test_dedup)
cdb_add_test(test_reclaim)
cdb_add_test(test_overflow_nib)
cdb_add_test(test_overflow_extent_B)
cdb_add_test(test_audit)
# --- #37: crypto RNG env-routing + commit-signature verification + audit taxonomy ---
cdb_add_test(test_crypto_rng_env)
cdb_add_test(test_commit_sig_verify)
cdb_add_test(test_audit_taxonomy)
cdb_add_test(test_audit_chain_xproc)
# --- #54: audit-trail residuals F2 (REVISION), F3 (BATON on reclaim/compact), F4 (serialize) ---
cdb_add_test(test_audit_revision_f2)
cdb_add_test(test_audit_baton_f3)
cdb_add_test(test_audit_serialize_f4)
cdb_add_test(test_crdt)
cdb_add_test(test_cmbql_crud)
cdb_add_test(test_pool_doc_insert)
cdb_add_test(test_e2e_lifecycle)
cdb_add_test(test_fault_sweep)
cdb_add_test(test_idblocks)
cdb_add_test(test_cdb_wire_depth)

# The suites that use several stores again, with one open store of each
# model at a time, so a store closed while still in use shows up here.
foreach(name test_link test_fts test_vec test_ts test_table test_rowgroup)
  set(full_name "combolite-core:${name}_cap1")
  add_test(NAME "${full_name}" COMMAND ${name})
  set_tests_properties("${full_name}" PROPERTIES
    LABELS "combolite-core"
    ENVIRONMENT CDB_TEST_MAX_OPEN=1)
endforeach()

# The vector suites again with the fake accelerator installed (spec 18.11):
# they must give exactly the same results; the graph suite's crash sweep
# runs with it too.
foreach(name test_vec test_graph)
  set(full_name "combolite-core:${name}_accel")
  add_test(NAME "${full_name}" COMMAND ${name})
  set_tests_properties("${full_name}" PROPERTIES
    LABELS "combolite-core"
    ENVIRONMENT CDB_TEST_ACCEL=1)
endforeach()

# The real devices (spec 18.11), when their backend is built. Without a
# usable device the test exits 77: skipped, not passed. AddressSanitizer
# must leave the shadow gap unprotected for the CUDA driver to map memory.
if(CDB_ACCEL_CUDA)
  cdb_add_test(test_accel_cuda
    SUBMODULE "combolite-accelerator"
    LIBS combolite_accel
    PROPERTIES SKIP_RETURN_CODE 77
    ENVIRONMENT "ASAN_OPTIONS=protect_shadow_gap=0")
endif()
if(CDB_ACCEL_CUDA OR CDB_ACCEL_VULKAN)
  cdb_add_bench(bench_accel)
  target_link_libraries(bench_accel PRIVATE combolite_accel)
endif()
if(CDB_ACCEL_CUDA OR CDB_ACCEL_VULKAN)
  cdb_add_test(test_accel_open
    SUBMODULE "combolite-accelerator"
    LIBS combolite_accel
    PROPERTIES SKIP_RETURN_CODE 77
    ENVIRONMENT "ASAN_OPTIONS=protect_shadow_gap=0;LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan_drivers.supp")
endif()
if(CDB_ACCEL_VULKAN)
  cdb_add_test(test_accel_vulkan

# --- #18 coverage ratchet: increment tests ---
cdb_add_test(test_crypto_cov)
cdb_add_test(test_eval_branch)
cdb_add_test(test_overflow_cov)
cdb_add_test(test_audit_cov)
cdb_add_test(test_db3_cov)
cdb_add_test(test_db4_cov)
cdb_add_test(test_doc2_cov)
cdb_add_test(test_table_cov2)
cdb_add_test(test_compile_query_cov)
cdb_add_test(test_compile_proc_cov)
    SUBMODULE "combolite-accelerator"
    LIBS combolite_accel
    PROPERTIES SKIP_RETURN_CODE 77
    ENVIRONMENT "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan_drivers.supp")
  # The checked-in SPIR-V must come from the shader sources (spec 18.5).
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    set(spirv_test "combolite-accelerator:check_spirv")
    add_test(NAME "${spirv_test}" COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/gen_spirv.py --check)
    set_tests_properties("${spirv_test}" PROPERTIES LABELS "combolite-accelerator")
  endif()
endif()

# --- #18 coverage ratchet: increment test registrations ---
cdb_add_test(test_crypto_cov)
cdb_add_test(test_eval_branch)
cdb_add_test(test_overflow_cov)
cdb_add_test(test_audit_cov)
cdb_add_test(test_db3_cov)
cdb_add_test(test_db4_cov)
cdb_add_test(test_doc2_cov)
cdb_add_test(test_table_cov2)
cdb_add_test(test_compile_query_cov)
cdb_add_test(test_compile_proc_cov)
cdb_add_test(test_crypto_cov2)
cdb_add_test(test_crypto_sig_agility)
cdb_add_test(test_table_cov3)
cdb_add_test(test_robustness_f56)

# --- #35: query-engine front-end ---
cdb_add_test(test_cmbql_operators_text)
cdb_add_test(test_db_query)
cdb_add_test(test_cmbql_grammar_abuse)
cdb_add_test(test_trigger_dispatch_edge)
cdb_add_test(test_db_query_edge)

# --- #56: blob-store extras (external attachments, doc-body compression,
#          CMBQL blob create/read opcode) ---
cdb_add_test(test_blob_external)
cdb_add_test(test_doc_compress)
cdb_add_test(test_proc_blob_opcode)

# --- #107 slice 1: Speed-tenet performance-regression gate ---
# Deterministic work-metric bench. Needs the faultdev device (combolite_testing)
# for a hermetic pager workload, so it also links combolite_testing. It reads
# counters that exist only in a -DCDB_PERF_COUNTERS=ON build; OFF it still compiles
# (default ctest build) and exits non-zero if ever run. Benches are not ctest
# targets; scripts/perf_gate.sh builds + runs this in a dedicated ON build.
add_executable(bench_perf_gate bench_perf_gate.c)
target_link_libraries(bench_perf_gate PRIVATE combolite combolite_testing)
target_include_directories(bench_perf_gate PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(bench_perf_gate PRIVATE ${CDB_WARNINGS})

# Counter unit tests (AC1-AC3). Guarded: with CDB_PERF_COUNTERS OFF (default ctest
# build) it compiles + reports a skip (suite stays green); ON it asserts the
# deterministic counter behaviour.
cdb_add_test(test_perf_counters)

# The gate's own shell test (AC4-AC9, incl. the chaos red->green proof). Runs the
# whole gate against a dedicated ON build in its own temp dir (hermetic).
add_test(NAME "combolite-core:test_perf_gate"
  COMMAND ${CMAKE_COMMAND} -E env
    "CDB_PERF_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "bash" "${PROJECT_SOURCE_DIR}/tests/test_perf_gate.sh")
set_tests_properties("combolite-core:test_perf_gate" PROPERTIES
  LABELS "combolite-core" TIMEOUT 900)

# --- ADR-0017 F0: public consumer-API facade skeleton ---
# Facade tests build against ONLY the public header + the engine via the
# combolite library (the facade .c is the single src/<->public bridge).
cdb_add_test(test_facade_version)
cdb_add_test(test_facade_roundtrip)
cdb_add_test(test_facade_failclosed)

# Round-trip chaos variant (red->green proof): the SAME binary run with
# CDB_FACADE_CHAOS=1 must FAIL, proving the round-trip gate goes red. Registered
# manually so it carries a distinct test name from the plain run above.
add_test(NAME "combolite-core:test_facade_roundtrip_chaos" COMMAND test_facade_roundtrip)
set_tests_properties("combolite-core:test_facade_roundtrip_chaos" PROPERTIES
  LABELS "combolite-core"
  ENVIRONMENT "CDB_FACADE_CHAOS=1"
  WILL_FAIL TRUE)

# Opaque-boundary + no-engine-logic gate mirrored in-process; needs the repo
# root to read the header/impl text.
cdb_add_test(test_facade_opaque)
target_compile_definitions(test_facade_opaque PRIVATE CDB_FACADE_SRCDIR="${PROJECT_SOURCE_DIR}")

# --- ADR-0018 F1: CMBQL query submission + streaming row iteration ---
# Adversarial: round-trip, compile-error, empty, typed columns, bound parameter
# (not interpolated), fail-closed null/oversize, guarded double-close, forced
# open-failure leak-freedom, streaming/conn-reclaim. ASan+UBSan.
cdb_add_test(test_facade_query)

# Query chaos variant (red->green proof): the SAME binary run with
# CDB_FACADE_QUERY_CHAOS=1 mis-maps a column, so the round-trip assert fails and
# WILL_FAIL passes - proving the query gate goes red.
add_test(NAME "combolite-core:test_facade_query_chaos" COMMAND test_facade_query)
set_tests_properties("combolite-core:test_facade_query_chaos" PROPERTIES
  LABELS "combolite-core"
  ENVIRONMENT "CDB_FACADE_QUERY_CHAOS=1"
  WILL_FAIL TRUE)

# --- ADR-0039 F2: CMBQL writes + DDL + typed-create through the facade ---
# Adversarial: author->write->read round-trip, document DDL/DML, typed vector
# create, fail-closed null/oversize/param-bound/malformed, bad table/vector config,
# and DDL-inside-a-transaction rejection. ASan+UBSan.
cdb_add_test(test_facade_exec)

# Exec chaos variant (red->green proof): the SAME binary run with
# CDB_FACADE_EXEC_CHAOS=1 lets a valid statement compile but skips the mutation, so
# the round-trip read-back finds 0 rows and WILL_FAIL passes - proving the write
# path is really exercised.
add_test(NAME "combolite-core:test_facade_exec_chaos" COMMAND test_facade_exec)
set_tests_properties("combolite-core:test_facade_exec_chaos" PROPERTIES
  LABELS "combolite-core"
  ENVIRONMENT "CDB_FACADE_EXEC_CHAOS=1"
  WILL_FAIL TRUE)

# Enclave authoring through the facade (db-combolite#203).
cdb_add_test(test_facade_enclave)

# Enclave chaos variant (red->green): with the INSERT skipped, the enclave-open
# read finds 0 rows instead of 1, so WILL_FAIL passes - proving the authored,
# encrypted write is really exercised through the facade.
add_test(NAME "combolite-core:test_facade_enclave_chaos" COMMAND test_facade_enclave)
set_tests_properties("combolite-core:test_facade_enclave_chaos" PROPERTIES
  LABELS "combolite-core"
  ENVIRONMENT "CDB_FACADE_EXEC_CHAOS=1"
  WILL_FAIL TRUE)
