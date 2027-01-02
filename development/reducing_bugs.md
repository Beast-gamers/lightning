# Reducing Bugs Plan

Date: 2026-03-01 (Asia/Karachi)  
Scope: reduce wrong-output / parity / semantic bugs in Lightning compiler + interpreter, with emphasis on object/dynamic typing edges already tracked in `development/OBJECT_SYSTEM_BUGS.md`.

## Goals
- Eliminate wrong-output cases first (native/interp disagreement, silent bad lowering, wrong type coercion).
- Preserve parity: native compile/run and `--run` interp must agree on supported cases.
- Keep fallback safety: prefer `FL_UNSUP`/compile fallback over wrong interp output; interp suite gates require `FALLBACKS=0` for covered tests.
- Keep changes root-cause and narrow; avoid static limits/workarounds.
- Maintain zero compiler warnings (`cc -Wall -Wextra -pedantic -std=c99`).

## Non-goals / constraints
- No new language features unless required to fix a bug.
- No object-model redesign in one jump (Bug #3 dual representation needs staged work).
- No committing binaries, `/tmp` artifacts, or unrelated dirty files.
- Every code-fix batch must pass all 4 suites with `LTNG_BOLT=1`:
  - `bash development/tests/run_tests.sh`
  - `bash development/tests/run_tests_interp.sh`
  - `bash development/tests2/run_tests.sh`
  - `bash development/tests2/run_tests_interp.sh`
- For interp runs keep `FALLBACKS=0` (fresh `LTNG_RUN_LOG`).

## Bug inventory (current)

### A. Wrong-output / typing bugs (highest priority)
1. **Bug #7 (open, narrowed): dynamic/no-schema read typing is weak in `+` lowering**
   - Symptom fixed (narrow): whole-buffer `atof(<dynamic expr>) + "string literal"` miscompiled as numeric-then-concat (`get(p,"name")+"!"` => `0!`/wrong). Fixed by lowering to `_ltng_add_sn(inner, "lit")` and interp nested `/*ltngsync:*/` stmt-expr support.
   - Remaining repro/gap: same shape with string-typed ident RHS (`let bang="!"; get(p,"name") + bang`) still takes wrong path (currently yields numeric-like wrong result in native lowering path / wrong output risk).
   - Root area: `source_code/compiler/source/src/parser_expr.c` (`+` handling around whole-buffer `atof(...)` dynamic expr), `interp.c` expr evaluation/parity.
   - Risk: wrong output (critical). Any fix must not break indirect-call/normal numeric parsing.

2. **Bug #7 general form (open): dynamic string result + non-literal string expression**
   - Includes string ident, string member/call results, grouped exprs, and cases where dynamic value is not represented as whole-buffer `atof(<expr>)` but still typed ambiguously.
   - Needs a typed/structural rule, not token-shape-only hacks.

3. **Interp/native parity traps around lowered C snippets**
   - Interp must evaluate only safe/recognized lowered forms; otherwise fall back (`FL_UNSUP`) rather than guessing.
   - Recent fix: nested `/*ltngsync:*/` stmt-exprs in `parse_primary`.

### B. Object-model semantic bugs (high, but staged)
4. **Bug #3 (partial): dual representation desync (flattened fields vs objh handle)**
   - Dot-set updates flattened fields only; objh mutation doesn't sync flattened; pre-existing handles can diverge.
   - Expression-call sync exists for direct/non-variadic lowered path; variadic/indirect/AST expr-call paths still risky.
   - Fix strategy: define canonical sync rule, then instrument all mutation/call boundaries with tests per boundary.

5. **Bug #5 (gap/risk): interp no-schema bracket set falls back for non-`V_OBJ` base**
   - Safe fallback today, but indicates representation split and costs interp coverage.

6. **Bug #6 (partial): equality/printing semantics**
   - Identity compare for objects/arrays; inline object-literal compare normalized to bool.
   - Deep structural equality still undefined/unimplemented.

### C. Typing/robustness gaps (medium)
7. **Bug #9 (risk): unquoted key acceptance broader than variable naming standard**
   - Accepts `TOKEN_IDENT` or `token_is_name()` except true/false/null.

8. **Bug #10 (gaps): missing object features** (delete/has/iteration/computed literal keys/spread/merge/clone/equality helpers)
   - Feature gaps, not wrong-output bugs; handle after correctness bugs.

9. **Computed-read result typing** (from Bug #4B limits)
   - Computed object reads type as dynamic/stringish (`TYPE_NULL` result) causing downstream typing weakness.

## Prioritized execution plan

### Phase 1 — Close Bug #7 wrong-output gap safely (start here)
**Objective:** make dynamic-object/call string reads concatenate correctly with string-typed plain identifiers (not calls/indexing/member exprs) in native+interp, without regressing numeric/indirect-call cases.

**Steps**
1. Reproduce and lock failing case as a focused test:
   - `get(p,"name") + bang` where `bang` is a string var.
   - also mixed literal/ident/numeric: `get(p,"name")+"!"`, `get(p,"name")+bang`, `p[k]+5`.
2. Implement narrow parser fix in `parser_expr.c`:
   - only trigger when left side is whole-buffer `atof(<expr>)` dynamic/numeric-wrapper candidate (existing guard) and `+` is present.
   - only accept RHS plain string IDENT when symbol is TYPE_STRING/TYPE_CHAR and next token is not `(`, `[`, `.` (plain var reference only).
   - emit `_ltng_add_sn(inner, <cname>)` and consume only that ident token.
   - do not consume/rewrite for calls/member/index expressions.
3. Keep interp parity (no new interp-eval guesswork needed for this lowered form; existing string-add path applies).
4. Add regression test under `development/tests/runtime/` with `.expected`.
5. Run focused checks, then all 4 suites with `LTNG_BOLT=1`.

**Acceptance**
- New regression passes native + interp (`--run`) with no fallback.
- Existing `phase5_indirect_call_in_expr.ltng` still compiles/runs.
- 4 suites green, interp `FALLBACKS=0`.

### Phase 2 — Generalize Bug #7 beyond plain ident RHS
**Objective:** handle dynamic-left + string-typed RHS expressions safely.
- Add structural detection for RHS string-typed expression results (without consuming tokens incorrectly).
- Prefer a localized AST/type-aware lowering path over token peeking hacks.
- Cover cases: string var (done in Phase 1), string param, parenthesized string expr, string call result, `obj.field` string, computed object read string.
- Add regressions incrementally.

### Phase 3 — Dual-representation sync (Bug #3) boundary audit
**Objective:** remove stale-read/stale-write divergence.
- Inventory every flattened<->objh crossing: arg boxing, call returns, dot/set, bracket set, computed-key set, loop/func param binding, interp mirrors.
- Define canonical rule (single source of truth + explicit sync points) and enforce it.
- Add regressions for each fixed boundary (native + interp).

### Phase 4 — Interp parity / fallback cleanup (safe only)
- For Bug #5, either support handle-form no-schema bracket set in interp or keep fallback but document/contain.
- Remove only fallbacks proven parity-safe by regressions + suite gates.

### Phase 5 — Semantics cleanup
- Decide/implement object equality/print semantics (identity vs deep) and document.
- Tighten key validation (Bug #9) with compatibility tests.

## Validation protocol (every batch)
1. Build: `cd source_code/compiler && make -j4` (zero warnings).
2. Focused repros: native emit/compile/run and `--run` interp; confirm `rc=0` and `FALLBACKS=0` when interp path is used.
3. 4 suites, sequential, `LTNG_BOLT=1`, absolute paths:
   - Suite 1 native
   - clear `/tmp/opencode` (after Suite 1 native passes)
   - Suite 1 interp
   - Suite 2 native
   - Suite 2 interp
4. Record pass/fail/fallback/time lines in commit/PR notes.
5. Commit source-only.

## First implementation batch (completed)
- Phase 1, Bug #7: add plain string-ident RHS support for dynamic `atof(<expr>) + <string ident/literal>` lowering, with regression and full 4-suite gate.
- Status: done (local validation complete).
- Changes:
  - `source_code/compiler/source/src/parser_expr.c`: for whole-buffer dynamic `atof(<expr>) + ...` where RHS is string literal or plain string/char ident (not followed by `(` `[` `.`), lower to `_ltng_concat_dyn(2, inner, rhs)` (always-concat, string-wins) instead of leaving numeric concat path.
  - `development/tests/runtime/phase6_object_computed_key_concat.ltng` (+ `.expected`): covers literal and plain-ident RHS plus numeric computed-key addition.
- Validation (LTNG_BOLT=1, sequential):
  - Suite 1 native: `PASS=294 FAIL=0 SKIP=0` (`TIME=10:06 (606s) AVG_PER_TEST=2.061s TESTS=294`)
  - Suite 1 interp: `PASS=294 FAIL=0 SKIP=0 FALLBACKS=0` (`TIME=01:24 (84s) AVG_PER_TEST=0.286s TESTS=294`)
  - Suite 2 native: `PASS=360 FAIL=0 SKIP=0` (`TIME=15:33 (933s) AVG_PER_TEST=2.592s TESTS=360`)
  - Suite 2 interp: `PASS=360 FAIL=0 SKIP=0 FALLBACKS=0` (`TIME=02:13 (133s) AVG_PER_TEST=0.369s TESTS=360`)

## Next batch
- Phase 2: structural/type-aware handling for dynamic-left + string-typed RHS expressions beyond plain ident/literal (paren string expr, string call result, member/index string result), without token-consumption breakage; add regressions per shape.

### Confirmed Phase 2 repros (2027-01-02, on a2c979d)
- `get(p,"name") + getSuffix()` where `getSuffix()` returns a string literal => native/interp output `0!` (wrong, should be `alice!`). RHS is a known-string-returning no-arg call; current fix excludes ident+LPAREN.
- `get(p,"name") + (bang)` (parenthesized string ident) => expected wrong with current atom-only handling (not yet fixed/added as test).
- Wrapper-return case: `function getName(o){ return get(o,"name") }` then `write(getName(p))` returns empty (separate bug; not caused by Phase 1). Needs investigation (return typing/boxing of computed-key result through nested call).

### Implementation note
- Safe direction: save lexer position, speculatively parse RHS expression type, accept only provably TYPE_STRING/TYPE_CHAR RHS and then emit concat; otherwise restore lexer and fall back to normal path. Must not consume tokens on non-string path. Must preserve existing numeric-add behavior for unknown RHS.
