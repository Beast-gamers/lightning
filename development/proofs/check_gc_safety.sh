#!/usr/bin/env bash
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
echo "GC safety model: PROVED (Z3, model-level)"
