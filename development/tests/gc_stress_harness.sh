#!/usr/bin/env bash
_SUITE_T0=$(date +%s)
set -euo pipefail

# Deterministic GC stress harness (Phase 4 / item 19).
# Runs selected stress programs under plain, LTNG_GC=1, and LTNG_GC=force.
# Uses clang+ASan when available. Exits nonzero on any mismatch/crash/leak.

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
COMPILER="$ROOT/source_code/builds/bin/ltng"
TMP="${TMPDIR:-/tmp}/ltng_gc_stress_$$"
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

if [ ! -f "$COMPILER" ]; then
  echo "compiler not found: $COMPILER" >&2
  echo "build with: (cd source_code/compiler && make clean && make -j4)" >&2
  exit 2
fi
COMPILER_BIN="$TMP/ltng"
cp "$COMPILER" "$COMPILER_BIN"
chmod +x "$COMPILER_BIN"

CASES=(
  "$ROOT/development/tests/runtime/phase5_gc_stress.ltng"
)
_gc_cases=0

have_clang=0
if command -v clang >/dev/null 2>&1; then
  have_clang=1
fi

run_case() {
  local src="$1" mode="$2" ccbin="$3" label="$4"
  local base out err rc
  base="$(basename "$src" .ltng)"
  out="$TMP/${base}.${label}.out"
  err="$TMP/${base}.${label}.err"
  rc=0
  if [ -n "$mode" ]; then
    env LTNG_GC="$mode" ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 60 "$ccbin" >"$out" 2>"$err" || rc=$?
  else
    env -u LTNG_GC ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 timeout 60 "$ccbin" >"$out" 2>"$err" || rc=$?
  fi
  if [ $rc -ne 0 ]; then
    echo "FAIL run $base mode=${mode:-plain} label=$label rc=$rc" >&2
    tail -20 "$err" >&2 || true
    return 1
  fi
  printf '%s' "$out"
}

for src in "${CASES[@]}"; do
  _gc_cases=$((_gc_cases+1))
  base="$(basename "$src" .ltng)"
  echo "== $base =="
  LTNG_BOLT=1 "$COMPILER_BIN" --emit-c "$src" "$TMP/${base}.c" >"$TMP/${base}.emit.err" 2>&1

  # plain compiler build
  cc -O1 -g -o "$TMP/${base}.plain" "$TMP/${base}.c" -lm >"$TMP/${base}.cc.err" 2>&1
  ref="$(run_case "$src" "" "$TMP/${base}.plain" "plain")"
  for mode in 1 force; do
    got="$(run_case "$src" "$mode" "$TMP/${base}.plain" "gc${mode}")"
    diff -u "$ref" "$got" >/dev/null || { echo "FAIL output mismatch $base mode=$mode" >&2; diff -u "$ref" "$got" >&2 || true; exit 1; }
  done

  if [ "$have_clang" -eq 1 ]; then
    clang -fsanitize=address -g -O1 -fno-omit-frame-pointer -o "$TMP/${base}.asan" "$TMP/${base}.c" -lm >"$TMP/${base}.asan.err" 2>&1
    ref_asan="$(run_case "$src" "" "$TMP/${base}.asan" "asan_plain")"
    for mode in 1 force; do
      got="$(run_case "$src" "$mode" "$TMP/${base}.asan" "asan_gc${mode}")"
      diff -u "$ref_asan" "$got" >/dev/null || { echo "FAIL asan output mismatch $base mode=$mode" >&2; diff -u "$ref_asan" "$got" >&2 || true; exit 1; }
    done
    echo "  ASAN plain/gc1/force: OK"
  else
    echo "  ASAN: skipped (clang not found)"
  fi
  echo "  plain/gc1/force: OK"
done

_SUITE_T1=$(date +%s); _SUITE_SEC=$((_SUITE_T1 - _SUITE_T0)); _SUITE_MIN=$((_SUITE_SEC/60)); _SUITE_REM=$((_SUITE_SEC%60))
_SUITE_TESTS=${_gc_cases:-0}
_SUITE_AVG=$(awk "BEGIN{if($_SUITE_TESTS>0) printf \"%.3f\", $_SUITE_SEC/$_SUITE_TESTS; else print \"0.000\"}")
printf "TIME=%02d:%02d (%ds) AVG_PER_TEST=%ss TESTS=%d\n" "$_SUITE_MIN" "$_SUITE_REM" "$_SUITE_SEC" "$_SUITE_AVG" "$_SUITE_TESTS"
echo "GC stress harness: PASS"
