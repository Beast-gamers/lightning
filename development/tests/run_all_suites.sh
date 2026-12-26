#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REPO_ROOT="$(cd "$ROOT/.." && pwd)"
MODE="${1:-sequential}" # sequential|parallel
_SUITE_T0=$(date +%s)

# build once
(cd "$REPO_ROOT/source_code/compiler" && make >/dev/null)
cp "$REPO_ROOT/source_code/builds/bin/ltng" /tmp/opencode/ltng
chmod +x /tmp/opencode/ltng 2>/dev/null || true
export LTNG_BOLT=1

if [ "$MODE" = "parallel" ]; then
  echo "== Running suite 1 and suite 2 in parallel =="
  LTNG_REBUILD=0 LTNG=/tmp/opencode/ltng TMP=/tmp/opencode/ltng_tests  bash "$ROOT/tests/run_tests.sh" > /tmp/ltng_suite1.log 2>&1 & p1=$!
  LTNG_REBUILD=0 LTNG=/tmp/opencode/ltng TMP=/tmp/opencode/ltng_tests2 bash "$ROOT/tests2/run_tests.sh" > /tmp/ltng_suite2.log 2>&1 & p2=$!
  c1=0; c2=0
  wait "$p1" || c1=$?
  wait "$p2" || c2=$?
  echo "---- suite 1 ----"; tail -n 20 /tmp/ltng_suite1.log
  echo "---- suite 2 ----"; tail -n 20 /tmp/ltng_suite2.log
  if [ "$c1" -ne 0 ] || [ "$c2" -ne 0 ]; then
    echo "SUITES FAILED (suite1=$c1 suite2=$c2)"
    _SUITE_T1=$(date +%s); _SUITE_SEC=$((_SUITE_T1 - _SUITE_T0)); printf "TOTAL_TIME=%02d:%02d (%ds)\n" $((_SUITE_SEC/60)) $((_SUITE_SEC%60)) "$_SUITE_SEC"
    exit 1
  fi
  echo "SUITES PASSED"
  _SUITE_T1=$(date +%s); _SUITE_SEC=$((_SUITE_T1 - _SUITE_T0)); printf "TOTAL_TIME=%02d:%02d (%ds)\n" $((_SUITE_SEC/60)) $((_SUITE_SEC%60)) "$_SUITE_SEC"
  exit 0
fi

echo "== Running suite 1 (sequential) =="
LTNG=/tmp/opencode/ltng TMP=/tmp/opencode/ltng_tests bash "$ROOT/tests/run_tests.sh"
echo "== Running suite 2 (sequential) =="
LTNG=/tmp/opencode/ltng TMP=/tmp/opencode/ltng_tests2 bash "$ROOT/tests2/run_tests.sh"
echo "SUITES PASSED"
_SUITE_T1=$(date +%s); _SUITE_SEC=$((_SUITE_T1 - _SUITE_T0)); printf "TOTAL_TIME=%02d:%02d (%ds)\n" $((_SUITE_SEC/60)) $((_SUITE_SEC%60)) "$_SUITE_SEC"
