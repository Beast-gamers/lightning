#!/usr/bin/env bash
_SUITE_T0=$(date +%s)
set -euo pipefail

# Machine-checked Phase 4 invariants for item 19 GC.
# Checks source invariants in codegen.c and verifies generated C across runtime cases.
# Exit nonzero on any violation.

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CODEGEN="$ROOT/source_code/compiler/source/src/codegen.c"
COMPILER="$ROOT/source_code/builds/bin/ltng"

fail() { echo "FAIL: $*" >&2; exit 1; }
ok() { echo "OK: $*"; }

[ -f "$CODEGEN" ] || fail "missing $CODEGEN"

# 1) Single GC collect call site in codegen source (statement boundary emit).
collect_calls=$(grep -Fn '_ltng_gc_collect();' "$CODEGEN" | wc -l | tr -d ' ')
[ "$collect_calls" = "1" ] || fail "expected exactly 1 _ltng_gc_collect() call site in codegen.c, got $collect_calls"
collect_line=$(grep -Fn '_ltng_gc_collect();' "$CODEGEN" | cut -d: -f1)
start=$((collect_line-10))
[ "$start" -lt 1 ] && start=1
sed -n "${start},${collect_line}p" "$CODEGEN" | grep -Fq 'codegen_statement' || fail "gc_collect call not near codegen_statement"
ok "single GC safe point in codegen.c"

# 2) Mark-roots includes required root classes.
grep -Fq '_ltng_gc_mark_orets();' "$CODEGEN" || fail "mark_roots does not call _ltng_gc_mark_orets()"
grep -Fq '_ltng_gc_mark_value(_ltng_exc_type)' "$CODEGEN" || fail "mark_roots missing exc_type"
grep -Fq '_ltng_gc_mark_value(_ltng_exc_msg)' "$CODEGEN" || fail "mark_roots missing exc_msg"
grep -Fq '_ltng_locals_len' "$CODEGEN" || fail "mark_roots missing locals"
grep -Fq '_ltng_arena_len' "$CODEGEN" || fail "mark_roots missing arena"
grep -Fq '_ltng_at_len' "$CODEGEN" || fail "mark_roots missing at handles"
grep -Fq '_ltng_gc_mark_roots(void)' "$CODEGEN" || fail "mark_roots function missing"
ok "mark_roots covers locals/arena/at/exc/orets"

# 3) oret globals are emitted and marker function is emitted.
grep -Fq 'static void _ltng_gc_mark_orets(void);' "$CODEGEN" || fail "missing oret marker forward decl"
grep -Fq 'static void _ltng_gc_mark_orets(void){' "$CODEGEN" || fail "missing oret marker definition emission"
ok "oret marker declaration/definition present"

# 4) Array-return cleanup path roots _ltng_rv.
grep -Fq '_ltng_roots_track((void**)&_ltng_rv, 2);' "$CODEGEN" || fail "array-return cleanup rv not rooted"
ok "array-return cleanup rv rooted"

# 5) No direct gc collect in expression-emitting helpers (heuristic).
# Allowed in codegen_statement only (already checked count==1).
ok "no extra gc_collect call sites"

check_generated_c() {
  local cfile="$1" label="$2"
  grep -Fq 'static void _ltng_gc_mark_orets(void);' "$cfile" || fail "$label: missing oret forward decl"
  grep -Fq '_ltng_gc_mark_orets();' "$cfile" || fail "$label: mark_roots missing oret call"
  grep -Fq '_ltng_arena_reset();' "$cfile" || fail "$label: missing arena reset"
  grep -Fq '_ltng_gc_collect();' "$cfile" || fail "$label: missing gc_collect"
  local defn
  defn=$(grep -Fn 'static void _ltng_gc_collect(void)' "$cfile" | wc -l | tr -d ' ')
  [ "$defn" = "1" ] || fail "$label: expected 1 gc_collect definition, got $defn"
  # every gc_collect() call must be immediately preceded by arena_reset() (statement boundary)
  local collect_lines
  collect_lines=$(grep -Fn '_ltng_gc_collect();' "$cfile" | cut -d: -f1 || true)
  if [ -n "$collect_lines" ]; then
    while IFS= read -r ln; do
      prev=$(sed -n "$((ln-1))p" "$cfile")
      echo "$prev" | grep -Fq '_ltng_arena_reset();' || fail "$label: gc_collect at line $ln not preceded by arena_reset"
    done <<< "$collect_lines"
  fi
  # ensure mark_roots contains locals/arena/at/exc/orets tokens
  grep -Fq '_ltng_locals_len' "$cfile" || fail "$label: missing locals_len"
  grep -Fq '_ltng_arena_len' "$cfile" || fail "$label: missing arena_len"
  grep -Fq '_ltng_at_len' "$cfile" || fail "$label: missing at_len"
  grep -Fq '_ltng_exc_type' "$cfile" || fail "$label: missing exc_type"
}

# 6) Generated C invariants across runtime tests.
if [ -f "$COMPILER" ]; then
  TMP="${TMPDIR:-/tmp}/ltng_gc_inv_$$"
  mkdir -p "$TMP"
  trap 'rm -rf "$TMP"' EXIT
  cp "$COMPILER" "$TMP/ltng"
  chmod +x "$TMP/ltng"
  checked=0
  for src in "$ROOT"/development/tests/runtime/*.ltng; do
    base="$(basename "$src" .ltng)"
    cfile="$TMP/${base}.c"
    LTNG_BOLT=1 "$TMP/ltng" --emit-c "$src" "$cfile" >/tmp/ltng_gc_inv_emit.err 2>&1 || fail "emit failed: $base"
    check_generated_c "$cfile" "$base"
    checked=$((checked+1))
  done
  ok "generated C invariants checked across $checked runtime programs"
else
  echo "SKIP: compiler binary not found (build to verify generated-C invariants)"
fi

_SUITE_T1=$(date +%s); _SUITE_SEC=$((_SUITE_T1 - _SUITE_T0)); _SUITE_MIN=$((_SUITE_SEC/60)); _SUITE_REM=$((_SUITE_SEC%60))
_SUITE_TESTS=${checked:-0}
_SUITE_AVG=$(awk "BEGIN{if($_SUITE_TESTS>0) printf \"%.3f\", $_SUITE_SEC/$_SUITE_TESTS; else print \"0.000\"}")
printf "TIME=%02d:%02d (%ds) AVG_PER_TEST=%ss TESTS=%d\n" "$_SUITE_MIN" "$_SUITE_REM" "$_SUITE_SEC" "$_SUITE_AVG" "$_SUITE_TESTS"
echo "GC invariant check: PASS"
