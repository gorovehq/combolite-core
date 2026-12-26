#!/usr/bin/env bash
#
# check_spec_xref.sh -- deterministic, fail-closed spec cross-reference gate
# (combolite-core#161 slice 2: the design/spec dogfood gate, cross-reference half).
#
# Two checks against the set of real spec sections (top-level 1..N from the
# docs/spec/NN-*.md filenames, plus every numbered heading in those files):
#
#   A. spec-internal references -- every "Section N(.N)*" written in docs/spec/
#      resolves to a real section;
#   B. code citations -- every "spec N.N(.N)*" in src/ and include/ resolves to a
#      real spec section.
#
# A dangling reference -- a renumbered, deleted, or withdrawn section (e.g. a
# lingering "Section 14.21" after 14.21 was withdrawn), or a typo -- fails the
# build. The corpus is clean today, so the gate is green now and red on the first
# stale reference. Bare "spec 17" code cites (no dot) and plural ref lists beyond
# their first number are out of scope (coverage gap, never a false positive).
#
# Out of scope (the Jev residue, #161): whether a cited section actually *says*
# what the citing text claims -- a calibrated-judge call, not a structural one.
#
# Usage:
#   check_spec_xref.sh              run the gate
#   check_spec_xref.sh --self-test  chaos: prove a dangling reference goes red
set -euo pipefail
IFS=$'\n\t'

repo_root="$(cd "$(dirname "$0")/.." && pwd)"
spec_dir="$repo_root/docs/spec"

declare -A VALID

# Populate VALID with every real section number: top-level sections from the
# docs/spec/NN-*.md filenames, plus every numbered heading in those files.
build_valid() {
    local f base n
    VALID=()
    for f in "$spec_dir"/[0-9][0-9]-*.md; do
        [ -e "$f" ] || continue
        base=$(basename "$f")
        n=$((10#${base%%-*}))
        VALID["$n"]=1
    done
    while read -r n; do
        [ -n "$n" ] && VALID["$n"]=1
    done < <(grep -hoE '^#{1,6} [0-9]+(\.[0-9]+)*' "$spec_dir"/[0-9][0-9]-*.md 2>/dev/null |
        sed -E 's/^#+ //')
}

# Scan the given files/dirs for references matching marker_re; for each, strip
# strip_re to get the bare section number and flag it if it is not in VALID.
# Prints each dangling reference; returns the dangling count.
scan() {
    local label="$1" marker_re="$2" strip_re="$3"
    shift 3
    local fails=0 file lineno body num
    while IFS= read -r hit; do
        [ -n "$hit" ] || continue
        file=${hit%%:*}
        lineno=${hit#*:}; lineno=${lineno%%:*}
        body=${hit#*:*:}
        num=$(printf '%s' "$body" | sed -E "s/^$strip_re//")
        if [ -z "${VALID[$num]:-}" ]; then
            printf '  %s:%s: %s "%s" -- no such spec section\n' \
                "${file#"$repo_root"/}" "$lineno" "$label" "$body"
            fails=$((fails + 1))
        fi
    done < <(grep -rnoE "$marker_re" "$@" 2>/dev/null || true)
    return "$fails"
}

self_test() {
    local tmp rc=0 out_a out_b arc brc
    tmp=$(mktemp -d)
    mkdir -p "$tmp/spec"
    printf '# 1. Title\n\n### 1.1 Sub\n' >"$tmp/spec/01-x.md"
    printf 'ok Section 1.1 here; bad Section 9.9 here\n' >"$tmp/spec/02-y.md"
    # check B fixture: a valid "spec 1.1" citation and a dangling "spec 8.8".
    printf '/* ok spec 1.1 */\n/* bad spec 8.8 */\n' >"$tmp/code.c"

    spec_dir="$tmp/spec"
    build_valid

    set +e
    out_a=$(scan "spec reference" '[Ss]ections? [0-9]+(\.[0-9]+)*' '[Ss]ections? ' "$tmp/spec"/[0-9][0-9]-*.md)
    arc=$?
    out_b=$(scan "code citation" 'spec [0-9]+\.[0-9]+(\.[0-9]+)*' 'spec ' "$tmp/code.c")
    brc=$?
    set -e

    rm -rf "$tmp"

    # Check A red path: dangling Section 9.9 flagged, valid Section 1.1 not.
    if [ "$arc" -eq 0 ]; then
        echo "self-test: a dangling reference (Section 9.9) was NOT flagged"; rc=1
    fi
    if ! printf '%s' "$out_a" | grep -q '9.9'; then
        echo "self-test: the dangling reference was not named in the output"; rc=1
    fi
    if printf '%s' "$out_a" | grep -q '"Section 1.1"'; then
        echo "self-test: a valid reference (Section 1.1) was wrongly flagged"; rc=1
    fi
    # Check B red path: dangling spec 8.8 flagged, valid spec 1.1 not.
    if [ "$brc" -eq 0 ]; then
        echo "self-test: a dangling citation (spec 8.8) was NOT flagged"; rc=1
    fi
    if ! printf '%s' "$out_b" | grep -q '8.8'; then
        echo "self-test: the dangling citation was not named in the output"; rc=1
    fi
    if printf '%s' "$out_b" | grep -q '"spec 1.1"'; then
        echo "self-test: a valid citation (spec 1.1) was wrongly flagged"; rc=1
    fi

    if [ "$rc" -ne 0 ]; then
        echo "SELF-TEST FAIL: the cross-reference check is broken." >&2
        exit 1
    fi
    echo "self-test OK: a dangling spec reference and a dangling code citation both go red; valid ones stay green."
}

run_gate() {
    [ -d "$spec_dir" ] || { echo "no docs/spec/ at $spec_dir" >&2; exit 1; }
    build_valid
    if [ "${#VALID[@]}" -eq 0 ]; then
        echo "no spec sections found under $spec_dir" >&2
        exit 1
    fi

    local a_fails=0 b_fails=0
    scan "spec reference" '[Ss]ections? [0-9]+(\.[0-9]+)*' '[Ss]ections? ' \
        "$spec_dir"/[0-9][0-9]-*.md || a_fails=$?
    scan "code citation" 'spec [0-9]+\.[0-9]+(\.[0-9]+)*' 'spec ' \
        "$repo_root/src" "$repo_root/include" || b_fails=$?

    local total=$((a_fails + b_fails))
    printf -- '--- %d valid sections; %d dangling spec reference(s), %d dangling code citation(s) ---\n' \
        "${#VALID[@]}" "$a_fails" "$b_fails"
    if [ "$total" -ne 0 ]; then
        echo "FAIL: spec cross-reference gate (fail-closed)." >&2
        exit 1
    fi
    echo "PASS: every spec reference and code citation resolves to a real section."
}

case "${1:-}" in
    --self-test) self_test ;;
    "") run_gate ;;
    -h | --help) sed -n '2,30p' "$0" | sed 's/^#\{1,\} \{0,1\}//' ;;
    *) echo "unknown argument: $1 (try --help)" >&2; exit 2 ;;
esac
