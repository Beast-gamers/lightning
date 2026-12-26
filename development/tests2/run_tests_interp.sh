#!/usr/bin/env bash
# Suite 2 runner variant: executes runtime cases through `ltng --run` (interpreter path).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REPO_ROOT="$(cd "$ROOT/.." && pwd)"
LTNG_SRC="$REPO_ROOT/source_code/builds/bin/ltng"
LTNG="${LTNG:-/tmp/opencode/ltng}"
TMP="${TMP:-/tmp/opencode/ltng_tests2_interp}"
mkdir -p "$TMP" "$(dirname "$LTNG")"
_SUITE_T0=$(date +%s)

if [ "${LTNG_REBUILD:-0}" = "1" ] || [ ! -x "$LTNG" ]; then
  (cd "$REPO_ROOT/source_code/compiler" && make >/dev/null)
  cp "$LTNG_SRC" "$LTNG"
  chmod +x "$LTNG" 2>/dev/null || true
fi
export LTNG_BOLT=1

PASS=0; FAIL=0; SKIP=0; FALLBACK=0; FALLBACK_CASES=""
fail() { echo "FAIL: $1"; echo "  $2"; FAIL=$((FAIL+1)); }
pass() { PASS=$((PASS+1)); }

run_case() {
  local name="$1" src="$2" expect="${3:-}" mode="${4:-run}"
  local base="$TMP/$(echo "$name" | tr '/ ' '__')"
  local exitfile="${src%.ltng}.exitcode"
  local stderrfile="${src%.ltng}.stderr"
  rm -f "$base" "$base.c" "$base.out" "$base.err" "$base.run.out" "$base.run.err" "$base.run.log"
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
  local run_log="$base.run.log"
  rm -f "$run_log"
  set +e
  LTNG_BOLT=1 LTNG_RUN_LOG="$run_log" "$LTNG" --run "$src" >"$base.run.out" 2>"$base.run.err"
  rc=$?
  set -e
  if [ -f "$run_log" ] && grep -q "FALLBACK:" "$run_log" 2>/dev/null; then
    FALLBACK=$((FALLBACK+1))
    FALLBACK_CASES="$FALLBACK_CASES
  - $name"
  fi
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
  if [ -n "$expect" ]; then
    if diff -u "$expect" "$norm_out" >/dev/null 2>&1; then
      pass
    else
      fail "$name" "output mismatch (rc=$rc)"
      diff -u "$expect" "$norm_out" | head -40 || true
    fi
  else
    if [ $rc -eq 0 ] || [ -n "$expected_rc" ]; then pass; else fail "$name" "runtime exit $rc"; fi
  fi
}

echo "== Lightning Suite 2 interpreter test run (all cases via --run) =="
echo "Interpreter: $LTNG --run"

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
echo "PASS=$PASS FAIL=$FAIL SKIP=$SKIP FALLBACKS=$FALLBACK"
if [ "$FALLBACK" -gt 0 ]; then
  echo "Fallback cases:$FALLBACK_CASES"
fi
_SUITE_T1=$(date +%s)
_SUITE_SEC=$((_SUITE_T1 - _SUITE_T0))
_SUITE_MIN=$((_SUITE_SEC / 60))
_SUITE_REM=$((_SUITE_SEC % 60))
_SUITE_TESTS=$((PASS+FAIL+SKIP))
_SUITE_AVG=$(awk "BEGIN{if($_SUITE_TESTS>0) printf \"%.3f\", $_SUITE_SEC/$_SUITE_TESTS; else print \"0.000\"}")
printf "TIME=%02d:%02d (%ds) AVG_PER_TEST=%ss TESTS=%d\n" "$_SUITE_MIN" "$_SUITE_REM" "$_SUITE_SEC" "$_SUITE_AVG" "$_SUITE_TESTS"
[ "$FAIL" -eq 0 ]
