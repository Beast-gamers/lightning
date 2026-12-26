#!/usr/bin/env bash
_SUITE_T0=$(date +%s)
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SMT="$ROOT/development/proofs/gc_safety.smt2"

command -v z3 >/dev/null 2>&1 || { echo "FAIL: z3 not found" >&2; exit 2; }

out="$(z3 -smt2 "$SMT")"
expected=$'unsat\nunsat\nunsat\nunsat\nunsat\nsat'

if [ "$out" != "$expected" ]; then
  echo "FAIL: unexpected Z3 results" >&2
  echo "expected:" >&2
  printf '%s\n' "$expected" >&2
  echo "got:" >&2
  printf '%s\n' "$out" >&2
  exit 1
fi

echo "OK: P1 no-gc-during-expression        (unsat counterexample)"
echo "OK: P2 root-class object not swept    (unsat counterexample)"
echo "OK: P3 reachable object not swept     (unsat counterexample)"
echo "OK: P4 sweep implies unmarked+cond    (unsat counterexample)"
echo "OK: P5 no-force keeps rc>0 unmarked   (unsat counterexample)"
echo "OK: sanity model satisfiable          (sat)"
_SUITE_T1=$(date +%s); _SUITE_SEC=$((_SUITE_T1 - _SUITE_T0)); printf "TIME=%02d:%02d (%ds) AVG_PER_TEST=%ss TESTS=%d\n" $((_SUITE_SEC/60)) $((_SUITE_SEC%60)) "$_SUITE_SEC" "$(awk "BEGIN{printf \"%.3f\", $_SUITE_SEC/6}")" 6
echo "GC safety model: PROVED (Z3, model-level)"
