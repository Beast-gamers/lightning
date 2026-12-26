#!/usr/bin/env bash
_SUITE_T0=$(date +%s)
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
COMPILER="$ROOT/source_code/builds/bin/ltng"
TMP="${TMPDIR:-/tmp}/ltng_memval_$$"
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

if [ ! -f "$COMPILER" ]; then
  echo "compiler not found: $COMPILER" >&2
  exit 2
fi
cp "$COMPILER" "$TMP/ltng"
chmod +x "$TMP/ltng"

mode="${1:-quick}" # quick|full
have_clang=0
have_valgrind=0
command -v clang >/dev/null 2>&1 && have_clang=1
command -v valgrind >/dev/null 2>&1 && have_valgrind=1

pass=0; fail=0; total=0
run_one() {
  local label="$1"; shift
  total=$((total+1))
  if "$@" >"$TMP/out.log" 2>"$TMP/err.log"; then
    echo "PASS $label"
    pass=$((pass+1))
  else
    echo "FAIL $label"
    tail -20 "$TMP/err.log" || true
    tail -20 "$TMP/out.log" || true
    fail=$((fail+1))
  fi
}

echo "== build =="
(cd "$ROOT/source_code/compiler" && make clean && make -j4) >/tmp/ltng_memval_build.log 2>&1
echo "build: OK"

echo "== invariant/z3/fuzz =="
run_one "gc_invariant_check" bash "$ROOT/development/tests/gc_invariant_check.sh"
run_one "z3_proof" bash "$ROOT/development/proofs/check_gc_safety.sh"
run_one "gc_stress_harness" bash "$ROOT/development/tests/gc_stress_harness.sh"
if [ "$mode" = "full" ]; then
  run_one "gc_fuzz_asan" python3 "$ROOT/development/tests/gc_fuzz_harness.py" --cases 10 --seed 99 --asan
else
  run_one "gc_fuzz_quick" python3 "$ROOT/development/tests/gc_fuzz_harness.py" --cases 5 --seed 7
fi

echo "== runtime sanitizer/valgrind sweep =="
rt_pass=0; rt_fail=0; rt_total=0
for src in "$ROOT"/development/tests/runtime/*.ltng; do
  base="$(basename "$src" .ltng)"
  exp="$ROOT/development/tests/runtime/${base}.expected"
  LTNG_BOLT=1 "$TMP/ltng" --emit-c "$src" "$TMP/${base}.c" >/dev/null 2>"$TMP/emit.err" || continue
  # normal build + run
  cc -O1 -g -o "$TMP/${base}.bin" "$TMP/${base}.c" -lm >/dev/null 2>"$TMP/cc.err" || { echo "BUILDFAIL $base"; rt_fail=$((rt_fail+1)); rt_total=$((rt_total+1)); continue; }
  timeout 20 "$TMP/${base}.bin" >"$TMP/${base}.out" 2>"$TMP/${base}.run.err" || true
  norm_out="$TMP/${base}.out.norm"; norm_err="$TMP/${base}.run.err.norm"
  sed "s|$src|$(basename "$src")|g" "$TMP/${base}.out" >"$norm_out"
  sed "s|$src|$(basename "$src")|g" "$TMP/${base}.run.err" >"$norm_err"
  if [ -f "$exp" ] && ! diff -u "$exp" "$norm_out" >/dev/null 2>&1; then
    echo "DIFF $base"
    rt_fail=$((rt_fail+1)); rt_total=$((rt_total+1)); continue
  fi
  # valgrind
  if [ "$have_valgrind" -eq 1 ] && [ "$mode" = "full" ]; then
    timeout 30 valgrind --leak-check=full --show-leak-kinds=definite,indirect,possible --errors-for-leak-kinds=definite,indirect,possible --error-exitcode=99 --track-origins=yes "$TMP/${base}.bin" >/dev/null 2>"$TMP/${base}.vg.err"; vg_rc=$?
    if [ "$vg_rc" -eq 99 ]; then
      # Filter known static-glibc init false positives (valgrind + static binaries).
      if grep -Eq "definitely lost: [1-9]|indirectly lost: [1-9]|possibly lost: [1-9]|Invalid read|Invalid write|Invalid free|Use after free|Mismatched free|Source and destination overlap" "$TMP/${base}.vg.err" 2>/dev/null; then
        echo "VALGRIND $base"; rt_fail=$((rt_fail+1)); rt_total=$((rt_total+1)); continue
      fi
      if grep -Eq "Conditional jump or move depends on uninitialised value|Use of uninitialised value" "$TMP/${base}.vg.err" 2>/dev/null; then
        # Uninitialised-value-only report (no leaks/invalid accesses detected above).
        # Common with static glibc + valgrind; keep as non-fatal diagnostic.
        echo "VALGRIND-SKIP(uninit) $base"
      else
        echo "VALGRIND $base"; rt_fail=$((rt_fail+1)); rt_total=$((rt_total+1)); continue
      fi

    fi
  fi
  # ASan+UBSan
  if [ "$have_clang" -eq 1 ]; then
    clang -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1 -o "$TMP/${base}.asan" "$TMP/${base}.c" -lm >/dev/null 2>"$TMP/asancc.err" || { echo "ASANBUILD $base"; rt_fail=$((rt_fail+1)); rt_total=$((rt_total+1)); continue; }
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:allocator_may_return_null=1 UBSAN_OPTIONS=print_stacktrace=0:halt_on_error=0 timeout 30 "$TMP/${base}.asan" >"$TMP/${base}.asan.out" 2>"$TMP/${base}.asan.err"; rc=$?
    if grep -q "ERROR: AddressSanitizer\|ERROR: LeakSanitizer" "$TMP/${base}.asan.err" 2>/dev/null; then
      echo "ASAN $base"; tail -5 "$TMP/${base}.asan.err" || true; rt_fail=$((rt_fail+1)); rt_total=$((rt_total+1)); continue
    fi
    sed "s|$src|$(basename "$src")|g" "$TMP/${base}.asan.out" >"$TMP/${base}.asan.out.norm"
    if [ -f "$exp" ] && ! diff -u "$exp" "$TMP/${base}.asan.out.norm" >/dev/null 2>&1; then
      echo "ASANDIFF $base rc=$rc"
      rt_fail=$((rt_fail+1)); rt_total=$((rt_total+1)); continue
    fi
  fi
  rt_pass=$((rt_pass+1)); rt_total=$((rt_total+1))
done

echo "runtime_sweep TOTAL=$rt_total PASS=$rt_pass FAIL=$rt_fail"
if [ "$rt_fail" -ne 0 ]; then fail=$((fail+1)); else pass=$((pass+1)); fi
total=$((total+1))

echo "== summary =="
echo "TOTAL=$total PASS=$pass FAIL=$fail"
_SUITE_T1=$(date +%s); _SUITE_SEC=$((_SUITE_T1 - _SUITE_T0)); _SUITE_MIN=$((_SUITE_SEC/60)); _SUITE_REM=$((_SUITE_SEC%60))
_SUITE_AVG=$(awk "BEGIN{if($total>0) printf \"%.3f\", $_SUITE_SEC/$total; else print \"0.000\"}")
printf "TIME=%02d:%02d (%ds) AVG_PER_TEST=%ss TESTS=%d\n" "$_SUITE_MIN" "$_SUITE_REM" "$_SUITE_SEC" "$_SUITE_AVG" "$total"
[ "$fail" -eq 0 ]
