#!/usr/bin/env bash
# Behavioural tests for the Speed-tenet perf gate (#107 slice 1): AC1 (nm symbol
# absence/presence), AC4 (reproducible JSON), AC5 (blocks on regression), AC6
# (fail-closed on bad input), AC7 (wall-clock advisory never blocks), AC8 (chaos
# red->green), AC9 (check.sh runs the gate). Hermetic: its own temp build dir.
set -euo pipefail
IFS=$'\n\t'

src="${CDB_PERF_SOURCE_DIR:-}"
if [ -z "$src" ]; then
    src="$(git -C "$(dirname "$0")" rev-parse --show-toplevel 2>/dev/null || echo "$(cd "$(dirname "$0")/.." && pwd)")"
fi
compare="$src/tests/perf/compare.py"
baseline="$src/tests/perf/baseline.json"
gate="$src/scripts/perf_gate.sh"
check="$src/scripts/check.sh"

work="$(mktemp -d)"
bd="$work/build"
trap 'rm -rf "$work"' EXIT

fail=0
pass() { printf 'ok   - %s\n' "$1"; }
bad() { printf 'FAIL - %s\n' "$1" >&2; fail=1; }

# Run a command, capture exit code without tripping set -e.
rc_of() { set +e; "$@" >/dev/null 2>&1; local r=$?; set -e; echo "$r"; }

# --- Build the ON bench once via the gate (also exercises AC5-green). ----------
echo "# building ON bench + running gate (GREEN expected)"
if [ "$(rc_of "$gate" --build-dir "$bd")" -eq 0 ]; then
    pass "test_gate_green_on_baseline (AC5 green)"
else
    bad "gate did not pass on the committed baseline"
fi
bench="$bd/tests/bench_perf_gate"
[ -x "$bench" ] || { echo "FAIL - bench binary missing after build" >&2; exit 1; }

# --- AC4: reproducible JSON work counts. ---------------------------------------
echo "# AC4 reproducible bench JSON"
out1="$work/out1.json"; out2="$work/out2.json"; base1="$work/base1.json"
"$bench" >"$out1"; "$bench" >"$out2"
if grep -q '"key_build_bytes"' "$out1" && grep -q '"key_cmp_bytes"' "$out1" \
   && grep -q '"pager_node_loads"' "$out1" && grep -q '"pager_key_cmps"' "$out1" \
   && grep -q '"advisory_ns_per_op"' "$out1"; then
    pass "test_bench_json_has_all_metrics"
else
    bad "bench JSON missing a metric or advisory field"
fi
python3 -I "$compare" --emit-baseline "$out1" >"$base1"
if [ "$(rc_of python3 -I "$compare" "$base1" "$out2")" -eq 0 ]; then
    pass "test_bench_json_reproducible (AC4)"
else
    bad "two bench runs produced different work counts"
fi

# --- AC5: blocks on regression (bench count exceeds baseline). ------------------
echo "# AC5 blocks on regression"
tampered="$work/tampered.json"
# A baseline one unit BELOW the real key_build_bytes => the bench now 'regresses'.
python3 -I - "$out1" "$tampered" <<'PY'
import json, sys
with open(sys.argv[1]) as f:
    m = json.load(f)["metrics"]
m = dict(m)
m["key_build_bytes"] -= 1
doc = {"tolerance_default": 0.0,
       "metrics": {k: {"count": int(v), "tol": 0.0} for k, v in m.items()}}
with open(sys.argv[2], "w") as f:
    json.dump(doc, f)
PY
if [ "$(rc_of python3 -I "$compare" "$tampered" "$out1")" -eq 1 ]; then
    pass "test_gate_blocks_on_regression (AC5)"
else
    bad "gate did not BLOCK when a work count exceeded baseline"
fi

# --- AC6: fail-closed on missing / invalid input. ------------------------------
echo "# AC6 fail-closed"
[ "$(rc_of python3 -I "$compare" "$work/does-not-exist.json" "$out1")" -eq 2 ] \
    && pass "test_fail_closed_missing_baseline" || bad "missing baseline did not fail closed"
echo 'not json {' >"$work/bad.json"
[ "$(rc_of python3 -I "$compare" "$work/bad.json" "$out1")" -eq 2 ] \
    && pass "test_fail_closed_invalid_baseline" || bad "invalid baseline did not fail closed"
[ "$(rc_of python3 -I "$compare" "$baseline" "$work/missing-bench.json")" -eq 2 ] \
    && pass "test_fail_closed_missing_bench" || bad "missing bench output did not fail closed"
# A gate run pointed at a non-existent source dir must fail closed (build cannot run).
[ "$(rc_of env CDB_PERF_SOURCE_DIR="$work/nope" "$gate" --build-dir "$work/nb")" -ne 0 ] \
    && pass "test_gate_fails_closed_on_bad_source" || bad "gate passed with a bad source dir"

# --- AC7: wall-clock advisory never blocks. ------------------------------------
echo "# AC7 wall-clock advisory only"
infl="$work/inflated_wallclock.json"
python3 -I - "$out1" "$infl" <<'PY'
import json, sys
with open(sys.argv[1]) as f:
    d = json.load(f)
# Same work counts, absurd wall-clock. The verdict must not change.
d["advisory_ns_per_op"] = {"key_ns": 9.9e12, "pager_ns": 9.9e12}
with open(sys.argv[2], "w") as f:
    json.dump(d, f)
PY
if [ "$(rc_of python3 -I "$compare" "$baseline" "$infl")" -eq 0 ]; then
    pass "test_wallclock_advisory_never_blocks (AC7)"
else
    bad "an inflated wall-clock changed the gate verdict"
fi

# --- AC8: chaos lever red -> green. --------------------------------------------
echo "# AC8 chaos red->green"
chaos="$work/chaos.json"
CDB_PERF_CHAOS=1 "$bench" >"$chaos"
red="$(rc_of python3 -I "$compare" "$baseline" "$chaos")"
green="$(rc_of python3 -I "$compare" "$baseline" "$out1")"
if [ "$red" -eq 1 ] && [ "$green" -eq 0 ]; then
    pass "test_chaos_lever_red_then_green (AC8)"
else
    bad "chaos lever did not prove red->green (red=$red green=$green)"
fi

# --- AC9: check.sh runs the gate; a chaos-surfaced regression fails check.sh. ---
echo "# AC9 check.sh runs the gate"
green_check="$(rc_of "$check" --build-dir "$bd")"
red_check="$(rc_of env CDB_PERF_CHAOS=1 "$check" --build-dir "$bd")"
if [ "$green_check" -eq 0 ] && [ "$red_check" -ne 0 ]; then
    pass "test_check_sh_runs_perf_gate (AC9)"
else
    bad "check.sh did not reflect the gate verdict (green=$green_check red=$red_check)"
fi

# --- AC1: the OFF build emits no counter symbols; the ON build does. ------------
echo "# AC1 counter symbols absent when flag OFF"
cc="${CC:-cc}"
off_o="$work/key_off.o"; on_o="$work/key_on.o"
if "$cc" -std=c99 -I"$src/include" -I"$src/src" -c "$src/src/cdb_key.c" -o "$off_o" 2>/dev/null \
   && "$cc" -std=c99 -DCDB_PERF_COUNTERS=1 -I"$src/include" -I"$src/src" -c "$src/src/cdb_key.c" -o "$on_o" 2>/dev/null; then
    if nm "$off_o" 2>/dev/null | grep -q 'cdb_key_perf_read'; then
        bad "OFF build unexpectedly exported cdb_key_perf_read"
    elif ! nm "$on_o" 2>/dev/null | grep -q 'cdb_key_perf_read'; then
        bad "ON build did not export cdb_key_perf_read"
    else
        pass "test_counters_absent_when_flag_off (AC1 nm)"
    fi
else
    echo "note - could not compile cdb_key.c standalone for the nm check; skipping AC1 nm" >&2
fi

echo "# ----"
if [ "$fail" -eq 0 ]; then
    echo "ALL perf-gate shell tests passed"
    exit 0
fi
echo "perf-gate shell tests FAILED" >&2
exit 1
