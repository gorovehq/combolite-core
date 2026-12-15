#!/usr/bin/env bash
# ADR-0019 F2 ABI-stability inventory gate (deterministic, fail-closed).
#
# The PUBLIC consumer ABI (include/combolite/cdb_db.h plus the two referenced
# contract enums it exposes by value - cdb_status from cdb_common.h and
# cdb_value_type from cdb_value.h) is the surface external consumers PIN. Within
# a major version, changes must be ADDITIVE-ONLY; a removed/renamed symbol, a
# changed signature, a reordered/resized public struct, or a renumbered enum
# value is a BREAKING change that requires a MAJOR bump.
#
# This gate makes that invariant mechanical instead of prose:
#   (A) FRESHNESS - regenerate the textual inventory from the headers and require
#       it to be byte-identical to the committed docs/abi/abi_inventory.txt
#       (no fuzzy match; a stale inventory fails).
#   (B) COMPATIBILITY - classify the committed inventory against the frozen
#       docs/abi/abi_baseline.txt: additive (only new lines) requires a MINOR
#       bump; breaking (any removed/changed line) requires a MAJOR bump; else
#       the gate goes RED.
#
# Extraction is compiler-free, deterministic awk/sed (no eval, no network); the
# headers are trusted in-repo input, read-only. Binary size/offset layout is
# locked separately by tests/test_abi_version.c (sizeof/offsetof), keeping this
# gate portable. Wired into scripts/check.sh beside the opaque-boundary and
# no-engine-logic gates; mirrored/driven hermetically by tests/test_abi_inventory.c.
#
# Usage:
#   check_abi_inventory.sh            # default: run (A) + (B), exit non-zero on any violation
#   check_abi_inventory.sh --print    # print the regenerated inventory to stdout
#   check_abi_inventory.sh --regenerate   # (re)write docs/abi/abi_inventory.txt
# Root override (for hermetic tests): CDB_ABI_ROOT=<dir>.
set -euo pipefail
IFS=$'\n\t'

root="${CDB_ABI_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}"
surface_header="$root/include/combolite/cdb_db.h"
common_header="$root/include/combolite/cdb_common.h"
value_header="$root/include/combolite/cdb_value.h"
inventory="$root/docs/abi/abi_inventory.txt"
baseline="$root/docs/abi/abi_baseline.txt"

die() {
  echo "abi-inventory FAIL: $1" >&2
  exit 1
}

for f in "$surface_header" "$common_header" "$value_header"; do
  [[ -f "$f" ]] || die "required header not found: $f"
done

# ---------------------------------------------------------------- comment strip
# A char-by-char state machine that removes /* */ and // comments while
# preserving line structure (so #define continuations stay intact) and never
# touching string literals. Deterministic, no eval.
strip_comments() {
  awk '
    BEGIN { in_block = 0; in_str = 0 }
    {
      line = $0; out = ""; i = 1; n = length(line)
      while (i <= n) {
        c = substr(line, i, 1); two = substr(line, i, 2)
        if (in_block) {
          if (two == "*/") { in_block = 0; i += 2; continue }
          i++; continue
        }
        if (in_str) {
          out = out c
          if (c == "\\") { out = out substr(line, i + 1, 1); i += 2; continue }
          if (c == "\"") { in_str = 0 }
          i++; continue
        }
        if (two == "/*") { in_block = 1; i += 2; continue }
        if (two == "//") { break }
        if (c == "\"") { in_str = 1; out = out c; i++; continue }
        out = out c; i++
      }
      print out
    }
  ' "$1"
}

# ------------------------------------------------------------- surface extractor
# Emits macro/enum/enumval/struct/field/opaque/func lines from the public header.
extract_surface() {
  strip_comments "$surface_header" | awk '
    function norm(s) {
      gsub(/[\t]/, " ", s)
      gsub(/\*/, " * ", s); gsub(/\(/, " ( ", s); gsub(/\)/, " ) ", s)
      gsub(/,/, " , ", s); gsub(/\[/, " [ ", s); gsub(/\]/, " ] ", s)
      gsub(/ +/, " ", s); sub(/^ +/, "", s); sub(/ +$/, "", s)
      return s
    }
    # --- macro pass (line oriented, \ continuation joined) ---
    {
      raw = $0
      if (cont) {                       # continuation of a #define
        body = body " " raw
        if (raw ~ /\\[ \t]*$/) { sub(/\\[ \t]*$/, "", body); next }
        cont = 0; emit_macro(body); next
      }
      if (raw ~ /^[ \t]*#[ \t]*define[ \t]/) {
        body = raw
        if (raw ~ /\\[ \t]*$/) { sub(/\\[ \t]*$/, "", body); cont = 1; next }
        emit_macro(body); next
      }
      if (raw ~ /^[ \t]*#/) next        # other preprocessor: skip from decl buffer
      if (raw ~ /^[ \t]*extern[ \t]+"C"/) next
      t = raw; sub(/^[ \t]+/, "", t); sub(/[ \t]+$/, "", t)
      if (t == "}") next                # the lone extern "C" close brace
      buf = buf " " raw                 # declaration buffer
    }
    function emit_macro(b,   rest, name, val) {
      sub(/^[ \t]*#[ \t]*define[ \t]+/, "", b)
      sub(/^[ \t]+/, "", b)
      if (b ~ /^[A-Za-z_][A-Za-z0-9_]*$/) return   # bare define (header guard): skip
      name = b; sub(/[ \t].*$/, "", name)
      val = b; sub(/^[^ \t]+[ \t]+/, "", val)
      print "macro " name " = " norm(val)
    }
    # --- declaration pass: brace-aware split of buf on top-level ; ---
    END {
      gsub(/[\n\t]/, " ", buf)
      n = length(buf); depth = 0; seg = ""
      for (i = 1; i <= n; i++) {
        c = substr(buf, i, 1)
        if (c == "{") depth++
        if (c == "}") depth--
        if (c == ";" && depth == 0) { classify(seg); seg = ""; continue }
        seg = seg c
      }
    }
    function classify(s,   t) {
      t = s; sub(/^ +/, "", t); sub(/ +$/, "", t)
      if (t == "") return
      if (t ~ /^typedef[ \t]+enum[ \t]/) { do_enum(t); return }
      if (t ~ /^typedef[ \t]+struct[ \t].*\{/) { do_struct(t); return }
      if (t ~ /^typedef[ \t]+struct[ \t]/) { do_opaque(t); return }
      if (t ~ /\(/) { do_func(t); return }
    }
    function do_enum(t,   name, body, k, m, parts, ord, mem, val) {
      name = t; sub(/^typedef[ \t]+enum[ \t]+/, "", name); sub(/[ \t{].*$/, "", name)
      body = t; sub(/^[^{]*\{/, "", body); sub(/\}[^}]*$/, "", body)
      print "enum " name
      k = split(body, parts, ",")
      ord = 0
      for (m = 1; m <= k; m++) {
        mem = parts[m]; gsub(/[ \t]+/, " ", mem); sub(/^ +/, "", mem); sub(/ +$/, "", mem)
        if (mem == "") continue
        if (mem ~ /=/) {
          val = mem; sub(/^[^=]*=/, "", val); sub(/^ +/, "", val); sub(/ +$/, "", val)
          name2 = mem; sub(/=.*$/, "", name2); sub(/ +$/, "", name2)
          print "enumval " name " " ord " " name2 " = " val
        } else {
          print "enumval " name " " ord " " mem
        }
        ord++
      }
    }
    function do_struct(t,   name, body, k, parts, f, fld, ord) {
      name = t; sub(/^typedef[ \t]+struct[ \t]+/, "", name); sub(/[ \t{].*$/, "", name)
      body = t; sub(/^[^{]*\{/, "", body); sub(/\}[^}]*$/, "", body)
      print "struct " name
      k = split(body, parts, ";")
      ord = 0
      for (f = 1; f <= k; f++) {
        fld = norm(parts[f])
        if (fld == "") continue
        print "field " name " " ord " " fld
        ord++
      }
    }
    function do_opaque(t,   name) {
      name = t; sub(/^typedef[ \t]+struct[ \t]+/, "", name)
      sub(/[ \t].*$/, "", name)
      print "opaque " name
    }
    function do_func(t,   ret, fname, params, pre) {
      t = norm(t)
      # fname = identifier immediately before the first "("
      pre = t; sub(/\(.*/, "", pre); sub(/ +$/, "", pre)
      fname = pre; sub(/^.* /, "", fname)
      ret = pre; sub(/ *[A-Za-z_][A-Za-z0-9_]*$/, "", ret)
      params = t; sub(/^[^(]*\(/, "", params); sub(/\)[^)]*$/, "", params)
      params = norm(params); if (params == "") params = "void"
      print "func " ret " " fname " ( " params " )"
    }
  '
}

# Extract a single named enum from an arbitrary public header, labelled so the
# contract enums it references by value are pinned too (renumbering is breaking).
extract_named_enum() {
  local file="$1" want="$2"
  strip_comments "$file" | awk -v want="$want" '
    {
      gsub(/[\n\t]/, " ", $0)
      buf = buf " " $0
    }
    END {
      # find: typedef enum <want> { ... } <want> ;
      re = "typedef[ ]+enum[ ]+" want "[ ]*\\{"
      if (match(buf, re) == 0) { exit 3 }
      rest = substr(buf, RSTART + RLENGTH)
      endp = index(rest, "}")
      if (endp == 0) { exit 3 }
      body = substr(rest, 1, endp - 1)
      print "contract-enum " want
      k = split(body, parts, ",")
      ord = 0
      for (m = 1; m <= k; m++) {
        mem = parts[m]; gsub(/[ ]+/, " ", mem); sub(/^ +/, "", mem); sub(/ +$/, "", mem)
        if (mem == "") continue
        if (mem ~ /=/) {
          val = mem; sub(/^[^=]*=/, "", val); sub(/^ +/, "", val); sub(/ +$/, "", val)
          nm = mem; sub(/=.*$/, "", nm); sub(/ +$/, "", nm)
          print "contract-enumval " want " " ord " " nm " = " val
        } else {
          print "contract-enumval " want " " ord " " mem
        }
        ord++
      }
    }
  '
}

# The full inventory: surface + the two referenced contract enums, canonically
# sorted (so cosmetic declaration reordering in the header is not a false delta -
# struct/enum ORDER is captured by the ordinals embedded in each line).
regenerate() {
  {
    extract_surface
    extract_named_enum "$common_header" cdb_status
    extract_named_enum "$value_header" cdb_value_type
  } | LC_ALL=C sort
}

# Full committed-inventory text (header comment + sorted body).
write_inventory_file() {
  {
    echo "# combolite public ABI inventory (ADR-0019 F2) - DO NOT hand-edit."
    echo "# Regenerate with tools/check_abi_inventory.sh --regenerate and review any delta."
    echo "# Authoritative surface: include/combolite/cdb_db.h plus the referenced contract"
    echo "# enums cdb_status (cdb_common.h) and cdb_value_type (cdb_value.h). cdb_env is a"
    echo "# separate pre-existing public contract and is out of this inventory's scope (ADR-0019)."
    regenerate
  }
}

# The comparable body of an inventory/baseline file: non-comment, non-blank
# lines, with the version-component macros removed (the version knob is not the
# surface; it is what a change is classified AGAINST).
compat_body() {
  grep -v '^#' "$1" | grep -v '^[[:space:]]*$' | grep -v '^macro CDB_ABI_VERSION'
}

version_part() { # file macroname -> integer value (0 if absent)
  local v
  v="$(grep -E "^macro $2 = " "$1" | head -n1 | sed -E 's/^macro [^=]+= *//')"
  [[ -n "$v" ]] && echo "$v" || echo 0
}

case "${1:-}" in
--print)
  regenerate
  exit 0
  ;;
--regenerate)
  mkdir -p "$(dirname "$inventory")"
  write_inventory_file >"$inventory"
  echo "abi-inventory: wrote $inventory"
  exit 0
  ;;
"") ;;
*) die "unknown argument: $1" ;;
esac

# -------- (A) freshness: regenerate must byte-match the committed inventory ----
[[ -f "$inventory" ]] || die "committed inventory missing: $inventory (run --regenerate)"
tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT
write_inventory_file >"$tmp"
if ! diff -u "$inventory" "$tmp" >/dev/null 2>&1; then
  echo "abi-inventory FAIL: committed inventory is STALE - regenerate it:" >&2
  diff -u "$inventory" "$tmp" >&2 || true
  exit 1
fi

# -------- (B) compatibility: committed inventory vs frozen baseline ------------
[[ -f "$baseline" ]] || die "frozen baseline missing: $baseline"

cur_major="$(version_part "$inventory" CDB_ABI_VERSION_MAJOR)"
cur_minor="$(version_part "$inventory" CDB_ABI_VERSION_MINOR)"
base_ver="$(grep -E '^# baseline-version:' "$baseline" | head -n1 | sed -E 's/^# baseline-version:[[:space:]]*//')"
[[ -n "$base_ver" ]] || die "baseline missing '# baseline-version:' header"
base_major="${base_ver%%.*}"
base_rest="${base_ver#*.}"
base_minor="${base_rest%%.*}"

inv_body="$(mktemp)"; base_body="$(mktemp)"
trap 'rm -f "$tmp" "$inv_body" "$base_body"' EXIT
compat_body "$inventory" | LC_ALL=C sort >"$inv_body"
compat_body "$baseline" | LC_ALL=C sort >"$base_body"

removed="$(LC_ALL=C comm -23 "$base_body" "$inv_body")"   # in baseline, gone from current
added="$(LC_ALL=C comm -13 "$base_body" "$inv_body")"     # new in current

if [[ -z "$removed" && -z "$added" ]]; then
  echo "abi-inventory OK: surface identical to baseline $base_ver (no ABI change)"
  exit 0
fi

if [[ -n "$removed" ]]; then
  # Breaking: a line disappeared or changed (changed = removed old + added new).
  if (( cur_major > base_major )); then
    echo "abi-inventory OK: BREAKING change carried by MAJOR bump ${base_major} -> ${cur_major}"
    exit 0
  fi
  echo "abi-inventory FAIL: BREAKING ABI change without a MAJOR bump (baseline $base_ver)." >&2
  echo "  removed/changed surface lines (each needs MAJOR+1):" >&2
  echo "$removed" | awk '{ print "    - " $0 }' >&2
  [[ -n "$added" ]] && { echo "  added/replacement lines:" >&2; echo "$added" | awk '{ print "    + " $0 }' >&2; }
  exit 1
fi

# Additive-only: new lines, nothing removed -> require a MINOR (or MAJOR) bump.
if (( cur_major > base_major || (cur_major == base_major && cur_minor > base_minor) )); then
  echo "abi-inventory OK: ADDITIVE change carried by bump ${base_ver} -> ${cur_major}.${cur_minor}.x"
  exit 0
fi
echo "abi-inventory FAIL: ADDITIVE ABI change without a MINOR bump (baseline $base_ver)." >&2
echo "  added surface lines (each needs at least MINOR+1):" >&2
echo "$added" | awk '{ print "    + " $0 }' >&2
exit 1
