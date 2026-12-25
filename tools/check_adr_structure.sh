#!/usr/bin/env bash
#
# check_adr_structure.sh -- deterministic, fail-closed ADR structural gate
# (combolite-core#161 slice 1: the design/spec dogfood gate, structural half).
#
# Checks every docs/adr/NNNN-*.md:
#   1. the number in the title matches the filename number -- across all three
#      title styles in use: "# N. ...", "# NNNN -- ...", "# ADR-NNNN: ...";
#   2. ADR numbers are unique (no two files share NNNN);
#   3. a Status, a Context, and a Decision(s) section are present.
# These are the format-agnostic common invariants of the current corpus, so the
# gate is green on today's ADRs and red on a mis-numbered, duplicate, or
# incomplete one. Number gaps are allowed (ADRs get superseded / skipped).
#
# Out of scope (the Jev residue, #161): whether a decision is *consistent with the
# hard constraints* -- that is a calibrated-judge call for the external JEV drive,
# not a structural check.
#
# Usage:
#   check_adr_structure.sh            run the gate
#   check_adr_structure.sh --self-test  chaos: prove the checks go red on a bad ADR
set -euo pipefail
IFS=$'\n\t'

repo_root="$(cd "$(dirname "$0")/.." && pwd)"
adr_dir="$repo_root/docs/adr"

# Extract the leading ADR number from a title line (line 1 of an ADR), across the
# three styles. Echoes the bare integer (no leading zeros), or nothing if none.
title_number() {
    printf '%s' "$1" | sed -nE 's/^# (ADR-)?0*([0-9]+).*/\2/p'
}

# Lint one ADR file against its expected number. Prints each failure; returns the
# number of failures (0 = clean). Pure over (path, expected-int) + file contents.
lint_file() {
    local file="$1" want="$2" fails=0 l1 tnum
    l1=$(head -1 "$file" 2>/dev/null || true)
    tnum=$(title_number "$l1")
    if [ -z "$tnum" ] || [ "$tnum" -ne "$want" ] 2>/dev/null; then
        printf '  %s: title number "%s" != filename number %s (line 1: %.48s)\n' \
            "$(basename "$file")" "${tnum:-none}" "$want" "$l1"
        fails=$((fails + 1))
    fi
    grep -qE '^(## Status|-? *\*\*Status:\*\*)' "$file" ||
        { printf '  %s: no Status\n' "$(basename "$file")"; fails=$((fails + 1)); }
    grep -qE '^## Context' "$file" ||
        { printf '  %s: no ## Context\n' "$(basename "$file")"; fails=$((fails + 1)); }
    grep -qE '^## Decisions?' "$file" ||
        { printf '  %s: no ## Decision\n' "$(basename "$file")"; fails=$((fails + 1)); }
    return "$fails"
}

self_test() {
    local tmp good bad rc=0
    tmp=$(mktemp -d)
    good="$tmp/0042-good.md"
    bad="$tmp/0042-bad.md"
    printf '# 42. A well-formed ADR\n\nDate: 2026-01-01\n\n## Status\n\nAccepted.\n\n## Context\n\nx\n\n## Decision\n\ny\n\n## Consequences\n\nz\n' >"$good"
    printf '# 99. Wrong number, missing sections\n\nnothing else\n' >"$bad"

    if ! lint_file "$good" 42 >/dev/null; then
        echo "self-test: a well-formed ADR was wrongly flagged"; rc=1
    fi
    if lint_file "$bad" 42 >/dev/null; then
        echo "self-test: a malformed ADR (wrong number, no sections) was NOT flagged"; rc=1
    fi
    rm -rf "$tmp"
    if [ "$rc" -ne 0 ]; then
        echo "SELF-TEST FAIL: ADR structural checks are broken." >&2
        exit 1
    fi
    echo "self-test OK: the gate flags a bad ADR (red) and passes a good one (green)."
}

run_gate() {
    local total=0 drift=0 file base num
    local -a nums=()
    [ -d "$adr_dir" ] || { echo "no docs/adr/ at $adr_dir" >&2; exit 1; }

    for file in "$adr_dir"/[0-9]*.md; do
        [ -e "$file" ] || continue
        base=$(basename "$file")
        num=$(printf '%s' "$base" | sed -nE 's/^([0-9]{4})-.*\.md$/\1/p')
        if [ -z "$num" ]; then
            printf '  %s: filename is not NNNN-kebab.md\n' "$base"
            drift=$((drift + 1))
            continue
        fi
        total=$((total + 1))
        nums+=("$num")
        lint_file "$file" "$((10#$num))" || drift=$((drift + $?))
    done

    # Uniqueness: no two ADR files share a number.
    local dup=""
    if [ "$total" -gt 0 ]; then
        dup=$(printf '%s\n' "${nums[@]}" | sort | uniq -d || true)
    fi
    if [ -n "$dup" ]; then
        while read -r d; do
            [ -n "$d" ] && { printf '  duplicate ADR number: %s\n' "$d"; drift=$((drift + 1)); }
        done <<<"$dup"
    fi

    printf -- '--- %d ADRs checked, %d problem(s) ---\n' "$total" "$drift"
    if [ "$drift" -ne 0 ]; then
        echo "FAIL: ADR structural gate (fail-closed)." >&2
        exit 1
    fi
    echo "PASS: all ADRs are well-formed and uniquely numbered."
}

case "${1:-}" in
    --self-test) self_test ;;
    "") run_gate ;;
    -h | --help) sed -n '2,24p' "$0" | sed 's/^#\{1,\} \{0,1\}//' ;;
    *) echo "unknown argument: $1 (try --help)" >&2; exit 2 ;;
esac
