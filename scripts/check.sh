#!/usr/bin/env bash
# Local-first aggregate gate for combolite-core (#107 slice 1 creates it).
#
# This is the canonical "run the gates locally before you push" entry point
# (master §1 CI-minimization: validate locally; hosted CI stays disabled under
# the active billing hold). It currently runs the Speed-tenet performance-
# regression gate; more gates (build, ctest, SAST) are wired in as later slices
# adopt this aggregator. Fail-closed: the first failing gate aborts with its exit
# code, so `check.sh` passes only when every gate it runs passes.
set -euo pipefail
IFS=$'\n\t'

script_dir="$(cd "$(dirname "$0")" && pwd)"

echo "== check.sh: Speed-tenet performance-regression gate (#107) =="
"$script_dir/perf_gate.sh" "$@"

echo "== check.sh: ADR-0017/0018 facade opaque-boundary gate =="
"$script_dir/../tools/check_opaque_boundary.sh"

echo "== check.sh: ADR-0017/0018 facade no-engine-logic gate =="
"$script_dir/../tools/check_no_engine_logic.sh"

echo "== check.sh: ADR structural gate (#161 slice 1) =="
"$script_dir/../tools/check_adr_structure.sh"

echo "== check.sh: spec cross-reference gate (#161 slice 2) =="
"$script_dir/../tools/check_spec_xref.sh"

echo "== check.sh: all gates passed =="
