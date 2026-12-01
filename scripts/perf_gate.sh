#!/usr/bin/env bash
# Speed-tenet performance-regression gate (#107, slice 1). Deterministic
# work-metric oracle: build the bench with CDB_PERF_COUNTERS=ON, run it, and
# compare each work-count metric against tests/perf/baseline.json. BLOCK (exit
# non-zero) on any regression. Fail CLOSED: a missing bench, a build error, a
# missing/invalid baseline, or a parse failure all exit non-zero -- an errored or
# skipped gate is a FAIL, never a pass. The bench's wall-clock numbers are printed
# as advisory only and never change the verdict.
#
# Usage:
#   scripts/perf_gate.sh                     run the gate (BLOCK on regression)
#   scripts/perf_gate.sh --update-baseline   regenerate the baseline (HUMAN-REVIEWED)
#   scripts/perf_gate.sh --build-dir DIR      use/create DIR as the ON build dir
#
# Env: CDB_PERF_SOURCE_DIR overrides the detected repo root.
set -euo pipefail
IFS=$'\n\t'

die() { printf '[perf-gate] FAIL (fail-closed): %s\n' "$*" >&2; exit 2; }

update_baseline=0
build_dir=""
while [ "$#" -gt 0 ]; do
    case "$1" in
        --update-baseline) update_baseline=1 ;;
        --build-dir) shift; [ "$#" -gt 0 ] || die "--build-dir needs an argument"; build_dir="$1" ;;
        -h|--help)
            sed -n '2,20p' "$0"; exit 0 ;;
        *) die "unknown argument: $1" ;;
    esac
    shift
done

# Repo root: explicit env, else git, else two levels up from this script.
script_dir="$(cd "$(dirname "$0")" && pwd)"
src="${CDB_PERF_SOURCE_DIR:-}"
if [ -z "$src" ]; then
    src="$(git -C "$script_dir" rev-parse --show-toplevel 2>/dev/null || echo "${script_dir%/scripts}")"
fi
[ -d "$src" ] || die "source dir not found: $src"

baseline="$src/tests/perf/baseline.json"
compare="$src/tests/perf/compare.py"
[ -f "$compare" ] || die "comparator missing: $compare"

command -v cmake >/dev/null 2>&1 || die "cmake not on PATH"
command -v python3 >/dev/null 2>&1 || die "python3 not on PATH"

[ -n "$build_dir" ] || build_dir="$src/build-perfgate"

# Configure + build ONLY the bench. The library is compiled with the perf flag
# (PUBLIC -> the bench inherits it). Sanitizers/xz off: the work counts are source
# increments, independent of optimisation/sanitizer, so this is the fast path and
# the counts are identical to any other build.
echo "[perf-gate] configuring ON build at: $build_dir"
cmake -S "$src" -B "$build_dir" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCDB_PERF_COUNTERS=ON \
    -DCDB_SANITIZE=OFF \
    -DCDB_WITH_XZ=OFF \
    -DCDB_BUILD_TESTS=ON >/dev/null \
    || die "cmake configure failed"
cmake --build "$build_dir" --target bench_perf_gate >/dev/null \
    || die "building bench_perf_gate failed"

bench="$build_dir/tests/bench_perf_gate"
[ -x "$bench" ] || die "bench binary not found: $bench"

bench_out="$(mktemp)"
trap 'rm -f "$bench_out"' EXIT

# Run the bench; a non-zero exit (e.g. built without the flag, degenerate
# workload) is a hard FAIL.
if ! "$bench" >"$bench_out"; then
    die "bench exited non-zero (see stderr above)"
fi
echo "[perf-gate] bench output: $(cat "$bench_out")"

if [ "$update_baseline" -eq 1 ]; then
    echo "[perf-gate] ========================================================"
    echo "[perf-gate]  REGENERATING BASELINE -- this is a HUMAN-REVIEWED action."
    echo "[perf-gate]  Only commit the new baseline for an INTENDED, reviewed"
    echo "[perf-gate]  change in hot-path work. Review the git diff before commit."
    echo "[perf-gate] ========================================================"
    new_baseline="$(python3 -I "$compare" --emit-baseline "$bench_out")" \
        || die "could not generate baseline from bench output"
    printf '%s\n' "$new_baseline" >"$baseline"
    echo "[perf-gate] wrote $baseline"
    exit 0
fi

[ -f "$baseline" ] || die "baseline missing: $baseline (run --update-baseline for an intended change)"

# Compare, isolated (-I) so a planted module cannot hijack the stdlib json import.
# compare.py exit codes: 0 GREEN, 1 regression (BLOCK), 2 fail-closed.
set +e
python3 -I "$compare" "$baseline" "$bench_out"
rc=$?
set -e
if [ "$rc" -eq 0 ]; then
    echo "[perf-gate] GREEN"
elif [ "$rc" -eq 1 ]; then
    echo "[perf-gate] RED: hot-path work regressed -- BLOCKING" >&2
else
    echo "[perf-gate] FAIL: gate errored (fail-closed)" >&2
fi
exit "$rc"
