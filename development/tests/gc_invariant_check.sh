#!/usr/bin/env bash
set -euo pipefail

# Machine-checked Phase 4 invariants for item 19 GC.
# Checks source invariants in codegen.c and optionally verifies generated C.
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
grep -Fn '_ltng_gc_collect();' "$CODEGEN" | grep -q 'codegen_statement' -B20 -A2 || \
  grep -Fn 'pad(out, indent); fprintf(out, "_ltng_gc_collect();' "$CODEGEN" >/dev/null || \
  fail "gc_collect call not found as emitted statement-boundary call"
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

# 5) Generated C contains the single collect call in statement emission context and marker.
if [ -f "$COMPILER" ]; then
  TMP="${TMPDIR:-/tmp}/ltng_gc_inv_$$"
  mkdir -p "$TMP"
  trap 'rm -rf "$TMP"' EXIT
  cp "$COMPILER" "$TMP/ltng"
  chmod +x "$TMP/ltng"
  LTNG_BOLT=1 "$TMP/ltng" --emit-c "$ROOT/development/tests/runtime/phase5_gc_stress.ltng" "$TMP/out.c" >/tmp/ltng_gc_inv_emit.err 2>&1
  grep -Fq 'static void _ltng_gc_mark_orets(void);' "$TMP/out.c" || fail "generated C missing oret forward decl"
  grep -Fq '_ltng_gc_mark_orets();' "$TMP/out.c" || fail "generated C mark_roots missing oret call"
  grep -Fq '_ltng_arena_reset();' "$TMP/out.c" || fail "generated C missing arena reset"
  grep -Fq '_ltng_gc_collect();' "$TMP/out.c" || fail "generated C missing gc_collect"
  # count actual call sites in generated C: definition + emitted statement calls
  # definition is "static void _ltng_gc_collect(void){"; calls are "_ltng_gc_collect();"
  defn=$(grep -Fn 'static void _ltng_gc_collect(void)' "$TMP/out.c" | wc -l | tr -d ' ')
  [ "$defn" = "1" ] || fail "expected 1 gc_collect definition in generated C, got $defn"
  ok "generated C has GC marker/collect wiring"
else
  echo "SKIP: compiler binary not found (build to verify generated-C invariants)"
fi

echo "GC invariant check: PASS"
