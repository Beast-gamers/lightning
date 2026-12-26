#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REPO_ROOT="$(cd "$ROOT/.." && pwd)"
LTNG_SRC="$REPO_ROOT/source_code/builds/bin/ltng"
LTNG="${LTNG:-/tmp/opencode/ltng}"
TMP="${TMP:-/tmp/opencode/ltng_tests2}"
mkdir -p "$TMP" "$(dirname "$LTNG")"
_SUITE_T0=$(date +%s)

if [ ! -x "$LTNG" ] || [ "${LTNG_REBUILD:-0}" = "1" ]; then
  (cd "$REPO_ROOT/source_code/compiler" && make >/dev/null)
  cp "$LTNG_SRC" "$LTNG"
  chmod +x "$LTNG" 2>/dev/null || true
fi
export LTNG_BOLT=1

PASS=0; FAIL=0; SKIP=0
fail() { echo "FAIL: $1"; echo "  $2"; FAIL=$((FAIL+1)); }
pass() { PASS=$((PASS+1)); }

run_case() {
  local name="$1" src="$2" expect="${3:-}" mode="${4:-run}"
  local base="$TMP/$(echo "$name" | tr '/ ' '__')"
  local exitfile="${src%.ltng}.exitcode"
  local stderrfile="${src%.ltng}.stderr"
  rm -f "$base" "$base.c" "$base.out" "$base.err" "$base.run.out" "$base.run.err"
  if [ "$mode" = "check" ]; then
    if "$LTNG" --check "$src" >"$base.out" 2>"$base.err"; then pass; else fail "$name" "expected check pass; $(tail -n 5 "$base.err" | tr '\n' ' ')"; fi
    return
  fi
  if [ "$mode" = "check_fail" ]; then
    if "$LTNG" --check "$src" >"$base.out" 2>"$base.err"; then fail "$name" "expected check failure but succeeded"; else pass; fi
    return
  fi
  if [ "$mode" = "emit_c" ]; then
    if "$LTNG" --emit-c "$src" "$base.c" >"$base.out" 2>"$base.err" && [ -s "$base.c" ]; then pass; else fail "$name" "emit-c failed; $(tail -n 5 "$base.err" | tr '\n' ' ')"; fi
    return
  fi
  if ! "$LTNG" "$src" "$base" >"$base.out" 2>"$base.err"; then
    fail "$name" "compile failed; rc=$?; $(tail -n 8 "$base.err" | tr '\n' ' ')"
    return
  fi
  chmod +x "$base" 2>/dev/null || true
  set +e
  "$base" >"$base.run.out" 2>"$base.run.err"
  rc=$?
  set -e
  local expected_rc=""
  if [ -f "$exitfile" ]; then expected_rc="$(tr -dc '0-9-' <"$exitfile")"; fi
  if [ -n "$expected_rc" ] && [ "$rc" -ne "$expected_rc" ]; then fail "$name" "expected exit $expected_rc but got $rc"; return; fi
  local norm_out="$base.run.out.norm" norm_err="$base.run.err.norm"
  sed "s|$src|$(basename "$src")|g" "$base.run.out" >"$norm_out"
  sed "s|$src|$(basename "$src")|g" "$base.run.err" >"$norm_err"
  if [ -f "$stderrfile" ]; then
    if ! diff -u "$stderrfile" "$norm_err" >/dev/null 2>&1; then
      fail "$name" "stderr mismatch (rc=$rc)"
      diff -u "$stderrfile" "$norm_err" | head -40 || true
      return
    fi
  fi
  if [ -n "$expect" ] && [ -f "$expect" ]; then
    if ! diff -u "$expect" "$norm_out" >/dev/null 2>&1; then
      fail "$name" "output mismatch (rc=$rc)"
      diff -u "$expect" "$norm_out" | head -40 || true
      return
    fi
  fi
  pass
}

echo "== Lightning test suite 2 =="
echo "Compiler: $LTNG"

while IFS= read -r src; do
  rel="${src#$ROOT/tests2/}"
  expect="${src%.ltng}.expected"
  if [ -f "$expect" ]; then
    run_case "$rel" "$src" "$expect" run
  else
    run_case "$rel" "$src" "" run
  fi
done < <(find "$ROOT/tests2" -name '*.ltng' | sort)

echo "---"
echo "PASS=$PASS FAIL=$FAIL SKIP=$SKIP"
_SUITE_T1=$(date +%s)
_SUITE_SEC=$((_SUITE_T1 - _SUITE_T0))
_SUITE_MIN=$((_SUITE_SEC / 60))
_SUITE_REM=$((_SUITE_SEC % 60))
_SUITE_TESTS=$((PASS+FAIL+SKIP))
_SUITE_AVG=$(awk "BEGIN{if($_SUITE_TESTS>0) printf \"%.3f\", $_SUITE_SEC/$_SUITE_TESTS; else print \"0.000\"}")
printf "TIME=%02d:%02d (%ds) AVG_PER_TEST=%ss TESTS=%d\n" "$_SUITE_MIN" "$_SUITE_REM" "$_SUITE_SEC" "$_SUITE_AVG" "$_SUITE_TESTS"
[ "$FAIL" -eq 0 ]
