# Plan: finish remaining `--run` fallbacks (18-case scan 0/18; Suite 1 has 5 corpus fallbacks)

## Current status (verified, 2026-12-26)
- 18-case runtime scan: **`TOTAL=18 FBS=0 WRONG=0`** (all runtime cases fully interpreted).
- Suite 1 native: **`PASS=274 FAIL=0 SKIP=0`**.
- Suite 1 interpreter: **`PASS=274 FAIL=0 SKIP=0 FALLBACKS=5`**, all in `development/code/` corpus:
  `array_test.ltng`, `example_strings.ltng`, `inc_dec_expr.ltng`, `object_params.ltng`, `string_multiplication.ltng`.
- Warning-clean build: `cc -Wall -Wextra -pedantic -std=c99` (zero warnings).

### Critical validation gap for the corpus cases
None of these 5 corpus files has a `.expected` file. `development/tests/run_tests_interp.sh` calls
`run_case "corpus/$b" "$t" "" run`, which checks **only `rc=0`** when `$expect` is empty. Today all 5
pass because `main.c` falls back to compile-and-run (`FALLBACK:` in `LTNG_RUN_LOG`). Removing the
fallback without checking stdout would silently accept WRONG output. Therefore **every batch must be
gated on exact stdout parity with the native binary**, using references captured from
`/tmp/ltng_dev75` (native build of current HEAD) into `/tmp/ref_<case>.out`:
- `array_test`: 136 lines
- `example_strings`: 9 lines
- `inc_dec_expr`: 14 lines
- `object_params`: 8 lines
- `string_multiplication`: 6 lines

Gate: `FALLBACKS=0` on the 5 cases, `diff -u /tmp/ref_<case>.out <interp stdout>` empty, 18-case scan
`TOTAL=18 FBS=0 WRONG=0`, Suite 1 native `274/0/0`, Suite 1 interp `274/0/0`; zero compiler warnings.

## Evidence: every fallback and hidden WRONG hazard (scratch probes, not committed)
A scratch log-and-continue build (`/tmp/ltng_lac3`, clears `FL_UNSUP` per statement and logs
`err` + lowered `value`) enumerated all statement-level `FL_UNSUP` sites per case. A first-`FL_UNSUP`
probe (`/tmp/ltng_probe`) recorded the exact failing node/lowered expression.

| Case | All `FL_UNSUP` sites (line / reason / lowered C) | Hidden WRONG when unsup ignored | Root cause |
|---|---|---|---|
| `array_test.ltng` | `220:1` `unsupported array assignment index`, value `(long long)(22)` (`set md[1][2] = 22`) | prints `2` instead of `22` | `NODE_ARRAY_SET` calls `eval_i0_from_body` on `n->array_index`; that helper rejects bodies containing `__i1`/`__i2`/`__idx = __i0 *` (added for multi-dim reads), so flattened 2D write falls into `FL_UNSUP`; when ignored, `idx=0` makes the out-of-range guard skip the write |
| `example_strings.ltng` | `13:1` `unsupported lowered expr`, `_ltng_repeat_dyn(bar,(long long)(5))`; `15:1` `_ltng_repeat_dyn("go ",(long long)(3))` | prints `null` | `_ltng_repeat_dyn` is not a builtin in `call_fn_by_name`; lowered string multiplication has no interpreter handler |
| `string_multiplication.ltng` | `2:1` `_ltng_repeat_dyn("*",(long long)(5))`; `5:1` `-`; `8:1` `"ab"`; `12:1` `"xy"`; `16:1` `"ha"` (num-on-left `3 * "ha"` lowers to `_ltng_repeat_dyn("ha",(long long)(3))`); `20:1` `_ltng_concat_dyn(2, "ab", _ltng_repeat_dyn("cd",(long long)(2)))` | prints 6 × `null` | same as above; plus nested `_ltng_repeat_dyn` inside `_ltng_concat_dyn` must be evaluated by the arg parser |
| `inc_dec_expr.ltng` | `10:1`, `18:1`, `24:1`, `30:1` `unsupported stmt-expr`: `({ double _t = atof(VAR); snprintf(VAR, sizeof(VAR), "%g", _t +/- 1.0); _t; })` (post float inc/dec on `x`, `y`, `z`) | **pre** float inc/dec (`write(++x)` etc.) silently prints old value without updating var: `/tmp/inc_pre.ltng` gives `5, 5` vs native `6, 6`, with `FBS=0` | `node_best_expr` chooses the source span `++x`/`x++` over the lowered stmt-expr; `parse_unary` parses `++x` as `+ +x` (no mutation), and float post/dec forms hit `unsupported stmt-expr` because existing narrow inc/dec handlers cover only `atoll`/`%lld` and bool strings |
| `object_params.ltng` | `19:5` `unsupported lowered expr`, `_ltng_objh_field(dest, "age")` | `show(person)` prints `17 / Person / Saim` vs native 3 blank lines; `outer__inner(p)` prints `42` vs native blank line | `node_best_expr` prefers source `p.age` over lowered `_ltng_objh_field(p,"age")`; interpreter resolves `p.age` from flattened schema (`p__age` etc.), whereas native passes object params via `_ltng_v_string(...)` (plain string, no `__ltng_objh:` handle) so `_ltng_objh_field` returns `""`. The existing `_ltng_objh_field` handler at `interp.c:5029` lives inside the `if(lowered[0]=='(' && lowered[1]=='{')` block, so a direct `_ltng_objh_field(IDENT, "field")` call is rejected by the `_ltng_obj_` guard at `interp.c:5282` |

Native C runtime semantics confirmed from emitted C:
- `codegen.c:3177`: `_ltng_repeat_dyn(const char *s, long long n)` → `n<0` clamps to 0, concatenates `s` `n` times.
- `codegen.c:3480`: `_ltng_objh_field(const char *s, const char *k)` → `_ltng_objh_unbox(s)`; returns `_ltng_objh_get(o,k)` only if `s` is an unboxable object handle, else `""`.
- `codegen.c:3366,3385`: object-typed parameters/returns pass `_ltng_v_string(_ltng_v_cstr(...))` — flattened string, **not** an object handle. This is why `show(person)` and `outer__inner(x)` print blank lines natively, while main-scope `person.age` / `b.age` (emitted as flattened `person__age` / `b__age` variables) still print `17` / `20`.
- `inc_dec_expr` emitted C: float pre form `({ double _n = (double)(atof(VAR) +/- 1.0); snprintf(VAR, sizeof(VAR), "%g", _n); _n; })`; float post form `({ double _t = atof(VAR); snprintf(VAR, sizeof(VAR), "%g", _t +/- 1.0); _t; })`; result printed with `printf("%g\n", (double)(...))`.

## Concrete fix plan (root-cause, narrow, ordered by risk)

### Batch 1: `_ltng_repeat_dyn` builtin (fixes `example_strings` + `string_multiplication`, 5 → 3 fallbacks)
1. In `call_fn_by_name` (`interp.c:2701`), next to the `_ltng_concat_dyn` builtin (`interp.c:2873`), add `_ltng_repeat_dyn`:
   - Expect `argc>=2`; `s = vtos(&argv[0])`, `n = vtoi(&argv[1])`; clamp `n<0` to `0`; cap total size safely; concatenate `s` `n` times; return `Vstr(result)`.
   - Free temporaries, no arena/gc dependency (mirrors `_ltng_concat_dyn` pattern).
2. Verify `parse_primary`'s generic call path evaluates the second arg `(long long)(5)` via existing C cast stripping and evaluates `"*"`/`bar` correctly, and that `call_fn_by_name` `_ltng_concat_dyn` evaluates nested `_ltng_repeat_dyn("cd",(long long)(2))` via `eval_expr_p`.
3. Gate: both cases `FBS=0` and exact stdout parity with `/tmp/ref_example_strings.out` and `/tmp/ref_string_multiplication.out`; 18-case scan still `FBS=0 WRONG=0`.

### Batch 2: flattened multidimensional `NODE_ARRAY_SET` (fixes `array_test`, 3 → 2 fallbacks)
1. Add `eval_multidim_arr_set_index(R*rt, Env*e, const char *body, long long *out)` as a companion to `eval_multidim_arr_get` (`interp.c:815`), reusing its exact parsing of `__iK = (int)(...)`, `__iK > 0 ? __iK - 1 : __iK + (DIM)`, `dim==1` negative-index adjustment, and `__idx = __idx * dims[k] + __iK` flat-index computation. Require `__i1` and `__idx` markers so it cannot affect 1D sets.
2. In `NODE_ARRAY_SET` (`interp.c:5889`), when `eval_i0_from_body` (`interp.c:900`) returns 0 (not -1) and `n->array_index` contains `__i1`, call the new helper and convert the 0-based `flat` to 1-based `flat + 1` before the existing bounds/store path. Respect native out-of-range no-op semantics (the existing `__i0 = (int)(` guard uses `b->v.a->n`; ensure flat index is checked against `b->v.a->n` rather than prematurely writing/growing), and preserve index-0 error behavior.
3. Gate: `array_test` `FBS=0` and exact parity with `/tmp/ref_array_test.out` (all 136 lines, including `22` at line 135); `corpus/test_arrays` and all 18 runtime cases unchanged.

### Batch 3: float pre/post inc/dec stmt-exprs (fixes `inc_dec_expr`, 2 → 1 fallback; also removes silent WRONG)
1. In `node_best_expr` (`interp.c:3178`) and/or the `eval_node` src/lowered preference (`interp.c:3936`), prefer lowered over source when `lowered` is a `({ double ... atof(VAR) ... snprintf(VAR, sizeof(VAR), "%g", ...) ... })` statement-expression. This is required because `src` (`++x`/`x++`) currently parses as `+ +x` with no mutation.
2. Add one narrow handler alongside the existing string-backed `atoll`/`%lld` inc/dec handler (`interp.c:2156`) covering both exact shapes:
   - pre: `double _n = (double)(atof(VAR) +/- 1.0); snprintf(VAR, sizeof(VAR), "%g", _n); _n;`
   - post: `double _t = atof(VAR); snprintf(VAR, sizeof(VAR), "%g", _t +/- 1.0); _t;`
   - Extract `VAR` from `atof(` and from `snprintf(`, require equality; extract `+ 1.0` / `- 1.0` from the first expression; compute `oldd=vton(&b->v)`, `newd=oldd+delta`; store a `%g`-formatted string in `b->v` (matching native `snprintf` output for `write(x)`); return `Vfloat(newd)` for pre, `Vfloat(oldd)` for post.
   - Do not generalize to arbitrary C statements; preserve the existing `atoll`/`%lld` int-string and bool-string handlers.
3. Gate: `inc_dec_expr` `FBS=0` and exact parity with `/tmp/ref_inc_dec_expr.out` (all 14 lines); also verify `/tmp/inc_pre.ltng` now gives `6, 6`; 18-case scan and Suite 1 unchanged.

### Batch 4: object-parameter `_ltng_objh_field` source-vs-lowered semantics (fixes `object_params`, 1 → 0 fallbacks)
1. In `node_best_expr` / `eval_node` preference, prefer lowered `_ltng_objh_field(IDENT, "field")` over source `IDENT.field` (so object-parameter field reads follow native lowered semantics, while main-scope flattened `person__age`/`b__age` reads continue on the source/schema path).
2. Move or duplicate the `_ltng_objh_field(...)` handler out of the `if(lowered[0]=='(' && lowered[1]=='{')` block (`interp.c:5029`) so a direct `_ltng_objh_field(IDENT, "field")` call is handled before the `_ltng_obj_` rejection (`interp.c:5282`).
3. Interpret `_ltng_objh_field` with native semantics: return field value only if the first argument is a true object handle (`__ltng_objh:` / `__ltng_obj:` string, or `V_OBJ` when it represents a handle); for a plain string (e.g. parameter `p` / `dest` stringified via `_ltng_v_string`), return `""`. Keep the existing `V_OBJ` field path for main-scope object variables that are handles.
4. Gate: `object_params` `FBS=0` and exact parity with `/tmp/ref_object_params.out` (3 leading blanks, `17`, `Saim`, blank, `20`, blank); `phase5_closures`, `phase5_obj_field_array_obj`, `phase5_objh_udm_array_stmt`, `phase5_arrays_objects_jagged`, and all 18 runtime cases unchanged.

## Execution order and standard validation
1. Batch 1 (lowest risk, fixes 2 cases) → Batch 2 → Batch 3 (must fix hidden WRONG) → Batch 4 (highest semantic risk).
2. Stop and debug root cause on any WRONG; fallback-safe over wrong full-interpret. No static limits/workarounds.
3. After each batch:
   - Warning-clean build:
     `cd /main/language/source_code/compiler && cc -Wall -Wextra -pedantic -std=c99 -o /tmp/ltng_dev76 source/src/main.c source/src/lexer.c source/src/parser_sym.c source/src/parser_expr.c source/src/parser_stmt.c source/src/codegen.c source/src/errors.c source/src/ir.c source/src/interp.c -lm`
   - 5-case corpus check: for each of the 5 cases, `rm -f /tmp/c.log; LTNG_BOLT=1 LTNG_RUN_LOG=/tmp/c.log /tmp/ltng_dev76 --run development/code/$f.ltng > /tmp/c.out 2>/tmp/c.err`, require `FALLBACK:` count 0 and `diff -u /tmp/ref_$f.out /tmp/c.out` empty.
   - 18-case scan (`bash /tmp/scan18_real.sh /tmp/ltng_dev76`): target `TOTAL=18 FBS=0 WRONG=0`.
   - Suite 1 native first (`LTNG_REBUILD=0 LTNG=/tmp/ltng_dev76 bash development/tests/run_tests.sh`), then Suite 1 interp (`LTNG_REBUILD=0 LTNG=/tmp/ltng_dev76 bash development/tests/run_tests_interp.sh`), target `PASS=274 FAIL=0 SKIP=0 FALLBACKS=0`.
   - Commit/push source-only `source_code/compiler/source/src/interp.c` (plus this plan doc when counts change). Do not commit binaries, `/tmp` artifacts, `source_code/builds/bin/ltng`, `-o`, generated `_ir` files, or unrelated dirty files. Suite 2 not requested.

## Status tracking for this phase
- [ ] Batch 1: `_ltng_repeat_dyn` builtin (`example_strings`, `string_multiplication`)
- [ ] Batch 2: flattened multi-dim `NODE_ARRAY_SET` (`array_test`)
- [ ] Batch 3: float pre/post inc/dec stmt-exprs + lowered preference (`inc_dec_expr`)
- [ ] Batch 4: object-param `_ltng_objh_field` lowered preference + native handle semantics (`object_params`)
- [ ] Final: Suite 1 interp `PASS=274 FAIL=0 SKIP=0 FALLBACKS=0`; 18-case `FBS=0 WRONG=0`; update this doc with measured results.

## Previous phase — Final result (verified, 2026-12-26)
- 18-case fallback scan: **`TOTAL=18 FBS=0 WRONG=0`** (all 18 runtime cases fully interpreted with matching stdout).
- Suite 1 native: **`PASS=274 FAIL=0 SKIP=0`**.
- Suite 1 interpreter: **`PASS=274 FAIL=0 SKIP=0 FALLBACKS=5`** (only corpus cases remain: `array_test`, `example_strings`, `inc_dec_expr`, `object_params`, `string_multiplication`).
- Warning-clean build: `cc -Wall -Wextra -pedantic -std=c99` (zero warnings).
- Landed commits (source-only `source_code/compiler/source/src/interp.c`):
  - `c19bc06` — **A (`phase3_array_return_chain`)**: call-result copy-chain scaffold parsing (`_ltng_v_null(`/comma-declared temps/2-arg push/insert), shallow `__ah_new_copy` arg recognition with correct bound check, whole-expression guard on `__ah->len` + `pop` in `has_mut`, and shared-`Arr*` base-assign acceptance.
  - `c7ceb15` — **B (`phase3_array_native_model`)**: safe var-pack source resolution (`__cacN__ah`) for `_ltng_concat_dyn` array-join stmt-expr, plus guarding the broad copy/pack stmt-expr handler so embedded `({ ... })` copy chains inside larger calls (e.g. `take(make().copy())`) are not hijacked.
  - `9574a26` — **C (`phase5_closure_mutable`)**: shared capture boxes matching emitted C's `_ltng_cap_mkbox(&local)`, with `\003<boxid>` closure segments, `Bind.cap_box`, `env_set` box sync, and a unified `bind_captures` used at all three capture-binding sites. Every `_ltng_cap_mkbox` capture is boxed (including read-only closures sharing a mutably captured local), so two closures over the same local observe one shared cell.
- Also validated with a shared-capture stress case (two closures over one local, multiple factory instances, nested closures), matching native output.

## Historical progress (verified, 2026-12-25)
- 18-case fallback scan (`LTNG_BOLT=1 LTNG_RUN_LOG=...`, 10s timeout, `FALLBACK:` count + stdout diff vs `.expected`): **`TOTAL=18 FBS=3 WRONG=0`**.
- Suite 1 native (`LTNG_REBUILD=0 LTNG=/tmp/ltng_dev74 bash development/tests/run_tests.sh`): **`PASS=274 FAIL=0 SKIP=0`** (not rerun this step; unchanged source semantics).
- Suite 1 interpreter-mode (`LTNG_REBUILD=0 LTNG=/tmp/ltng_dev74 bash development/tests/run_tests_interp.sh`): **`PASS=274 FAIL=0 SKIP=0 FALLBACKS=9`**.
- Suite 2: not run (not requested).

### Fully interpreted now (14/18)
`phase1_num_operations`, `phase1_step4_array_elem`, `phase1_step5_inference`, `phase3_array_literal_arg_and_call_index`, `phase3_arrays`, `phase3_forin_copy_slice`, `phase3_return_array_literal_and_length`, `phase5_arrays_objects_jagged`, `phase5_closures`, `phase5_gc_stress`, `phase5_obj_field_array_obj`, `phase5_object_array_fields`, `phase5_objh_udm_array_stmt`, `phase5_unlocked_transitions`.

### Remaining 18-case fallbacks (4/18, all MATCH on fallback)
`phase1_step5_ufcs_semantics`, `phase3_array_native_model`, `phase3_array_return_chain`, `phase5_closure_mutable`.

### This batch (source-only, safe)
- Applied lowered C-style casts in `eval_expr_p` (`(long long)/(int)/(double)/(float)/(char)`), fixing `phase1_conversions_step2` interp mismatch.
- Added V_BOOL 0-based lowered-char indexing compatibility for `b[0]=='t'` checks, fixing `phase1_step8_interaction` (`not b`).
- `NODE_WARN` now emits plain `Warning: ...` (matches expected/native stderr), fixing `terminal_warn_basic`.
- Added flat-multidim chained index handling in source/interp parsing (with array dim metadata / equal-dim inference), fixing `m22/cube222` interpolation in `corpus/test_arrays`.
- Fixed remaining `corpus/test_arrays.ltng` interp-only 5D/6D mismatch: early 4D+ lowered flat-multidim read shortcut in `eval_node` + dim-1 OOB adjustment in `eval_multidim_arr_get` for flattened extra-axis lowered dims; interp Suite 1 now 274/0.
- Fixed `phase1_step5_ufcs_semantics` fallback: added read-only UFCS builtin fallback for `contains`/`indexof` in `call_fn_by_name` (only when no user-defined function matches), so condition/value-consumed `h.contains(...)` no longer forces `FL_UNSUP`.
- `development/tests/run_tests_interp.sh` tracks/reports fallback count/cases via `LTNG_RUN_LOG`.

### Bool output redesign (landed, parity-safe)
- Boolean operator/comparison results print `true/false` in both native and `--run` interp (no `1/0` for bool-operator output).
- Interp: comparison/logical ops return Vbool (`Vbool_cmp`, `numf=1`) so vtos prints true/false; `typeof` reports `int` for comparison-bool (matches native) and `bool` for real bools/tobool (matches native).
- Native: codegen prints bool/comparison/logical/`strcmp(...)==/!=0` expression results as true/false with guards (no ternary/arithmetic misprint; stmt-expr comparison tail handled).
- Parser: comparison/logical ops set TYPE_BOOL with `arith_consumed_bool` guard; numeric-literal reset preserves comparison result type. Native/Interp Suite 1 remain green.

### Known remaining issues (historical; resolved above)
- 18-case fallbacks were 3 (all MATCH): `phase3_array_native_model`, `phase3_array_return_chain`, `phase5_closure_mutable`.

## Concrete fix plan (remaining 3)

### A. `phase3_array_return_chain` (call-result copy-chain / base-assign)
Symptoms (verified):
- Standalone `getArray().push(9)` (call-result copy-chain stmt-expr) returns wrong value with no fallback when copy_chain is made to accept the shape (`2` instead of `9`); `pop()` returns `3` instead of `2`.
- Base-assign statement UFCS on array (`e.mypush(3)` no-return) currently falls back (`base-assign array result`) because result is null but mutation is already visible via shared `Arr*`.

Required root-cause fixes:
1. **copy_chain source support for call-result unpack scaffold**: accept source form
   `char *__ahsrcN=_ltng_ds_new(_ltng_ah_box(_ltng_v_ah(FN(_ltng_v_null(),L,C,...)))); _ltng_ah *__ahN=_ltng_ah_unpack(__ahsrcN); ... _ltng_arr_copy(__ahN->d, ...)`
   (whitelist `_ltng_v_null(` and `_ltng_ah ` type token; keep existing guard against `_ltng_call_/_ltng_objh_/_ltng_add_/_ltng_try_`).
2. **copy_chain push/pop result correctness for this shape**: debug why `eval_copy_chain` does not return the pushed/popped scalar for the lowered form (push sets `__fres` via `_ltng_retbuf_fmt("%s",_ltng_v_cstr(__tdN[__tlN-1]))`, pop via `__pvN`). Instrument `eval_stmt_expr_value`/copy_chain to find which handler returns wrong value / why copy_chain returns 0, then fix the real cause (likely fmt-var extraction or result-production path for this exact lowered shape). Do not guess.
3. **base-assign array no-return**: in `NODE_CALL is_base_assign` array branch, if call returns `V_NULL` and receiver is still `V_ARR`, treat as in-place mutation success (shared `Arr*`) and do not FL_UNSUP. If call returns `V_ARR` different backing, copy back. If same backing, no-op.
4. **Regression gate**: after fix, `phase3_array_return_chain` must be FBS=0 WRONG=0; also confirm `phase3_base_udm_array_receiver` stays/ becomes correct.

### B. `phase3_array_native_model` (embedded copy stmt-expr mis-eval + join/concat)
Symptoms (verified):
- Standalone repro (no fallback today, wrong output): `take(make().copy())` where `make().copy()` is lowered as embedded stmt-expr with `_ltng_arr_copy/_ltng_ah_pack/_ltng_ah_unpack` inside a non-stmt-expr lowered call arg (`_ltng_v_cstr(take(... _ltng_v_array(_ltng_ah_unbox(({ ... copy ... }))) ...))`). `eval_expr_p` accepts/consumes it wrongly.
- The file itself currently falls back (safe) because another line triggers FL_UNSUP; removing fallback exposes the wrong value.
- A naive guard rejecting embedded `({` + copy/pack in site C fixes repro but regresses 18-case fallbacks (5–9 FBS), including `phase1_step5_ufcs_semantics` / `phase5_obj_field_array_obj`.

Required root-cause fixes:
1. **Do not silently accept complex embedded copy/pack stmt-exprs in generic eval_expr_p path**. Add a narrow rejection in site C only for embedded stmt-exprs containing copy/pack/unpack scaffolding (`_ltng_arr_copy(` or `_ltng_ah_unpack(` or `_ltng_ah_pack(`) *unless* handled by a dedicated safe evaluator.
2. **Add a dedicated safe evaluator for value-consumed call-result/packed array copy stmt-exprs used as args** (the `make().copy()` form): recognize the exact copy-to-pack stmt-expr shape, evaluate source call via existing lowered-call/call_fn_by_name path, produce a real `V_ARR` copy (not packed string), and allow it where needed. This must return a V_ARR so 1D arr_get / param binding works.
3. **Re-enable concat_dyn + array-join stmt-expr** (only for safe cases): the `write("a=" + id_arr(make()))` form is a `_ltng_concat_dyn` containing a join stmt-expr. Handle it by evaluating join stmt-expr to string and concatenating literal args; keep narrow (no generic C eval).
4. **Regression gate**: `phase3_array_native_model` FBS=0 WRONG=0; no increase in 18-case WRONG; keep suite 1 green.

### C. `phase5_closure_mutable` (mutable capture box) — only if provably safe
Symptoms:
- Lowered closure capture uses `_ltng_cap_mkbox(&n)` and capture loads/stores box; interp currently snapshot-captures only.

Plan (safe, minimal):
1. Represent mutable captures as shared heap boxes in interp closure env (e.g. `V_BOX`/ref cell wrapping a Val pointer shared by creator and closure), not C pointers.
2. When building closure for lowered capture string containing `_ltng_cap_mkbox(&name)` (or equivalent marker), bind captured name to a shared box created from current binding.
3. When closure reads/writes captured var, load/store through box; when outer scope is the same captured binding, it must see updates (shared cell).
4. If any capture form cannot be proven (unknown box origin/lifetime), keep `FL_UNSUP`.
5. **Regression gate**: `phase5_closure_mutable` FBS=0 WRONG=0; existing closure/GC suites unchanged.

## Execution order
1. Case 3 (copy_chain + base-assign) — smallest blast radius, clear repro.
2. Case 2 (silent wrong-eval guard + safe evaluator + concat/join) — must keep guard narrow.
3. Case 4 (mutable closure box) — only if semantics proven.
4. After each case: 18-case scan + targeted repros + Suite 1 interp; run native Suite 1 before final push.

## Rules / guardrails
- Root-cause fixes only; no static limits/workarounds; follow existing code patterns.
- Fallback-safe over wrong full-interpret. Never accept a case that becomes fully interpreted but WRONG.
- Zero compiler warnings: `cc -Wall -Wextra -pedantic -std=c99`.
- `--run` executes source directly (no `.c`); fallback compile must stay no-`.c` (`cc -x c - ...` temp binary, deleted).
- Run Suite 1 fully before Suite 2. Never run suites concurrently.
- 18-case scan must count `FALLBACK:` lines and diff stdout vs `.expected` (`WRONG` on mismatch).
- Commit source-only for code fixes (`source_code/compiler/source/src/*.c/*.h` as needed). Do not commit binaries, `/tmp` artifacts, `source_code/builds/bin/ltng`, `-o`, or unrelated dirty files.

## Standard validation (every batch)
1. Build warning-clean:
   `cd /main/language/source_code/compiler && cc -Wall -Wextra -pedantic -std=c99 -o /tmp/ltng_dev source/src/main.c source/src/lexer.c source/src/parser_sym.c source/src/parser_expr.c source/src/parser_stmt.c source/src/codegen.c source/src/errors.c source/src/ir.c source/src/interp.c -lm`
2. 18-case scan (count FBS + WRONG):
   `for f in development/tests/runtime/{phase1_num_operations,phase1_step4_array_elem,phase1_step5_inference,phase1_step5_ufcs_semantics,phase3_array_literal_arg_and_call_index,phase3_array_native_model,phase3_array_return_chain,phase3_arrays,phase3_forin_copy_slice,phase3_return_array_literal_and_length,phase5_arrays_objects_jagged,phase5_closure_mutable,phase5_closures,phase5_gc_stress,phase5_obj_field_array_obj,phase5_object_array_fields,phase5_objh_udm_array_stmt,phase5_unlocked_transitions}.ltng; do ... LTNG_BOLT=1 LTNG_RUN_LOG=/tmp/scan.log timeout 10 /tmp/ltng_dev --run "$f" ...; done`
3. Accept only if `WRONG=0` and `FBS` does not regress (target: decrease).
4. Suite 1 on the same binary: `LTNG_REBUILD=0 LTNG=/tmp/ltng_dev bash development/tests/run_tests.sh`.
5. Commit/push source-only when green. Update this plan file with measured counts.

## What was fixed already (do not regress)
- [x] Baseline 16 FBS (`04477c1`).
- [x] Arg/pack/unbox/call hardening (15 FBS).
- [x] Read-only closure capture/indirect dispatch (`fn\001name\002value` snapshot; mutable captures rejected) + cstr-wrapped indirect-call numeric coercion guard + narrow string inc/dec stmt-expr handler.
- [x] Empty-call obj-field array writeback handler.
- [x] Array-call ah-unpack length/element read handler.
- [x] Obj-field array pop/pop_index/contains/indexof expr handlers.
- [x] Fixed `NODE_ARRAY_SLICE` / obj-field slice semantics to native (`n=end-start`, 1-based start, exclusive end boundary). Removed prior WRONG on forin_copy_slice/gc_stress.
- [x] Allowed `__fi_*` for-in temp sources when bound as V_ARR (safe after slice fix).
- [x] Pure-read obj-field array element stmt-expr handler and `_ltng_objh_field(expr, field)` eval path.
- [x] Temp-array literal `sort/reverse` + `contains/indexof` + bool-string inc/dec + ah-pack join/read stmt-expr handlers.
- [x] `try_eval_lowered_call` arg parsing: cast-strip only known C casts (`(long long)/(double)/(int)/(long)`) and dispatch when `p2==')'` (real parse/dispatch bug).
- [x] Bool-from-string lowered pattern `(name[0]=='t'?1:0)` handled via actual bound value (interpreter stores bool as `V_BOOL`).
- [x] `eval_expr()` uses `parse_ternary` (matches `eval_expr_p`); narrow `_ltng_v_cstr(DIRECT_CALL)` eval path.
- [x] `node_best_expr` prefers lowered when source span is a truncated ternary (`?` without `:`) but lowered is complete.
- [x] `parse_primary` handles C-style casts.
- [x] `__ah->len` handler restricted to whole-expression length reads only (fixed WRONG on length comparisons). 
- [x] **10 FBS / 0 WRONG / Suite 1 PASS at `2891446`.**

## Remaining work (comprehensive, ordered by leverage/risk)

### Batch A (highest leverage): objh/array-object read stmt-exprs (target -1..-3)
**Cases:** `phase5_objh_udm_array_stmt`, `phase5_obj_field_array_obj`, `phase5_arrays_objects_jagged` (may also unblock others).

**Known root cause / evidence:**
- These fail on array-get/object-field read stmt-exprs that include objh unbox/field/str suffix shapes rejected by `arr_get_bodies_pure` / `pure_arr_get_body`.
- A previous broad attempt made `phase5_objh_udm_array_stmt` become `fb=0 WRONG` and regressed `phase1_num_operations` / `phase1_step4_array_elem` because interpreter array elements can be stored/observed as V_STR `"[object]"` handles (not `V_OBJ` / pipe-map), so naive field extraction returns wrong/empty values.
- Must match native/codegen representation: resolve obj handle consistently with runtime (`_ltng_objh_*` semantics), not by assuming `V_OBJ`.

**Plan:**
1. Reproduce each case's first UNSUP with `LTNG_INTERP_DEBUG=1` on a debug-instrumented temp binary (do not commit instrumentation).
2. Capture the exact lowered stmt-expr shape (from `FALLBACK:` / debug stop node) for the failing read.
3. Add a *narrow* pure-read handler only for the exact codegen shape(s):
   - `arr_get` + optional `objh_unbox(__av) ? objh_field(__av,"f") : _ltng_str(__av?__av:"")` / equivalent.
   - no new runtime mutations, no indirect calls, no ds/obj mutation helpers.
4. Resolve values by:
   - locating bound array (`V_ARR`) and index (same 1-based/negative rules as existing arr_get path);
   - if element is `V_OBJ`/pipe-map, read field directly;
   - if element is an obj-handle string/representation used by runtime, resolve through the same obj-handle/field mechanism the interpreter already uses (`_ltng_objh_field` / obj lookup path) only when representation is proven;
   - otherwise `FL_UNSUP` (fallback-safe).
5. Extend `pure_arr_get_body`/guarding only for those exact tokens; keep guard conservative.
6. Validate: 18-case scan (`WRONG=0`), confirm no regressions on `phase1_num_operations` / `phase1_step4_array_elem` / `phase5_object_array_fields`, then Suite 1.

**Accept criteria:** >=1 of these 3 flips to `OK MATCH` with no WRONG/regressions.

### Batch B: make()/copy()/slice/get temp-array chain (target -1)
**Cases:** `phase3_array_literal_arg_and_call_index` (primary), possibly helps `phase3_arrays`/`phase3_array_return_chain`.

**Known root cause / evidence:**
- After fixing temp-array sort/reverse/contains/indexof, this case still falls back on a make().copy()/slice/get chain stmt-expr (`_ltng_ah_unbox(_ltng_v_ah(make(...)))` + copy/slice + final element read).

**Plan:**
1. Debug first UNSUP node/value for `phase3_array_literal_arg_and_call_index`.
2. Identify the exact lowered chain shape (copy into temp, optional slice, then get/index) and confirm it is read-only/pure after construction.
3. Implement a narrow evaluator/handler for that exact shape:
   - evaluate source array/call result only when representable (`V_ARR`/pipe-backed array) and pure;
   - apply copy/slice with existing native-matching slice semantics;
   - perform final get/index with existing bounds semantics;
   - `FL_UNSUP` on any unknown helper/token/side effect.
4. Validate 18-case scan + Suite 1.

**Accept criteria:** `phase3_array_literal_arg_and_call_index` becomes `OK MATCH`.

### Batch C: UFCS/lowered stmt-expr value-consumed chains (target -1..-2)
**Cases:** `phase1_step5_ufcs_semantics`, `phase3_arrays` (and may help `phase3_array_return_chain`).

**Known root cause / evidence:**
- Remaining UFCS/value-consumed copy+push/sort/reverse/chain stmt-exprs are still UNSUP.
- Previous mutation handling is intentionally narrow (mutation whitelist, pure-source guards). Need exact-shape extension.

**Plan:**
1. Debug first UNSUP in `phase1_step5_ufcs_semantics` and `phase3_arrays` (separately).
2. For each, classify whether the lowered stmt-expr is:
   - pure/read-only value chain (safe to evaluate), or
   - mutation with explicit writeback/temp semantics (only safe if shape is exact and source is local/temp/pure).
3. Add one handler at a time for the exact shape (no generic stmt-expr executor).
4. Re-run 18-case scan after each accepted handler.

**Accept criteria:** flip at least 1 case with no WRONG.

### Batch D: return-array / call-result chain stmt-exprs (target -1..-2)
**Cases:** `phase3_array_return_chain`, `phase3_return_array_literal_and_length`, `phase3_array_native_model`.

**Known root cause / evidence:**
- Lowered call-result/return-array chains still contain stmt-exprs not covered by direct-call or array-read handlers.
- `phase3_array_native_model` previously involved for-in temp source issues; `__fi_*` is now allowed only when bound as V_ARR, but other native-model lowering shapes remain UNSUP.

**Plan:**
1. Debug first UNSUP per case (capture exact node/value).
2. Reuse existing safe primitives where possible (direct lowered call eval, arr_get read-only guard, objh_field eval, slice semantics) but only when full shape is proven.
3. For `phase3_array_native_model`, verify whether remaining blocker is:
   - temp materialization / concat/dyn array build stmt-expr,
   - a call-result chain with unsupported arg/container shape,
   - or a mixed obj/array representation issue.
   Implement the smallest proven-safe handler first.
4. Keep `FL_UNSUP` for any unresolved representation/side effect.

**Accept criteria:** flip at least 1 case with no WRONG.

### Batch E (last, high risk): mutable closure captures (target -1)
**Case:** `phase5_closure_mutable` (`phase5_closures` already OK).

**Known root cause / evidence:**
- Current closure handling is read-only snapshot only (`fn\001name\002value...`) and intentionally rejects mutable captures.
- `phase5_closure_mutable` requires real shared mutable capture semantics (box cell shared across closure and outer scope).

**Plan:**
1. Debug exact lowered closure/capture mutation shape (mkbox/box read/write/set sites).
2. Implement minimal cap-box shared-cell model in interpreter env/bindings:
   - represent captured mutable vars as shared cells/boxed refs;
   - reads/writes in closure and outer scope must observe same cell;
   - preserve existing read-only closure path for non-mutated captures.
3. Handle only the specific cap-box lowered forms used by codegen; reject unknown capture/mutation forms.
4. Validate `phase5_closures` + `phase5_closure_mutable` first, then full 18-case scan + Suite 1.

**Accept criteria:** `phase5_closure_mutable` becomes `OK MATCH`; `phase5_closures` unchanged.

## Suggested execution order
1. Batch A (best chance for -1..-3, but must avoid prior WRONG pattern)
2. Batch B (single-case focused)
3. Batch C (UFCS/arrays chain)
4. Batch D (return-array/native-model chains)
5. Batch E (mutable closure box semantics, highest semantic risk)

Stop after any batch that regresses semantics or creates WRONG; debug root cause before broadening.

## Status tracking
- [x] Baseline confirmed (16 FBS).
- [x] 15 FBS source-only fixes landed.
- [x] 11 FBS / 0 WRONG / Suite 1 PASS at `980f812`.
- [x] 10 FBS / 0 WRONG / Suite 1 PASS at `2891446` (target met).
- [x] **9 FBS / 0 WRONG / Suite 1 PASS (this batch, pending commit).**
- [x] Batch A (partial, safe infrastructure): narrow `arr_get`+objh_unbox/objh_field/str suffix handler (`pure_arr_get_body` allowlist + apply helper). Prevents WRONG on lossy `[object]` stringification by falling back (`FL_UNSUP`). Did not flip the 3 Batch A cases because elements become opaque/lossy after lowered call+writeback; root cause remains representation/writeback.
- [x] Batch B (partial): narrow `make()/direct-call + arr_copy + optional slice + get/pack` stmt-expr handler (moved to early eval_node path; also accepts existing-array-var pack source). **Flipped `phase3_return_array_literal_and_length` to OK MATCH**.
- [x] Batch B (continued): fixed `({..})` stmt-expr body extraction for sum-of-element-reads, added narrow int element-read (`atoll(_ltng_v_cstr(__ah->d[__i]))`) stmt-expr handling, and added strict `concat_dyn("arr=", <array-join stmt-expr>)` handler. **Flipped `phase3_array_literal_arg_and_call_index` to OK MATCH**.
- [x] Batch A (partial): preserved object/array identity through dynamic return boxing (`box_like_native`), `v_from_cstr` lowered-call arg eval, and TYPE_STRING LET coercion. **Flipped `phase5_objh_udm_array_stmt` to OK MATCH**.
- [x] Batch A complete: `phase5_obj_field_array_obj` and `phase5_arrays_objects_jagged` fully interpreted (FBS=5 / WRONG=0 / Suite 1 PASS).
- [ ] Batch C (`phase1_step5_ufcs_semantics` / `phase3_arrays`)
- [ ] Batch D (`phase3_array_return_chain` / `phase3_array_native_model`)
- [ ] Batch E (`phase5_closure_mutable`)
- [x] Stretch: `FBS < 10`, `WRONG=0`, Suite 1 PASS

## Final measured results (2026-12-26, source interp.c batch 3/4)
- Built warning-clean: `cd /main/language/source_code/compiler && cc -Wall -Wextra -pedantic -std=c99 -o /tmp/ltng_dev76e source/src/main.c source/src/lexer.c source/src/parser_sym.c source/src/parser_expr.c source/src/parser_stmt.c source/src/codegen.c source/src/errors.c source/src/ir.c source/src/interp.c -lm`
- 5 corpus fallback cases (`--run` vs native `/tmp/ref_*.out`, exact stdout): `example_strings fbs=0 diff=0`, `string_multiplication fbs=0 diff=0`, `array_test fbs=0 diff=0` (136 lines), `inc_dec_expr fbs=0 diff=0`, `object_params fbs=0 diff=0`.
- Batch 3 evidence: `/tmp/inc_pre.ltng` (`x=5; print ++x; print x`) => `6, 6` (was wrong `5, 5` with `FBS=0` before fix).
- 18-case scan (`bash /tmp/scan18_real.sh /tmp/ltng_dev76e`): `TOTAL=18 FBS=0 WRONG=0`.
- Suite 1 native: `LTNG_REBUILD=0 LTNG=/tmp/ltng_dev76e bash development/tests/run_tests.sh` => `PASS=274 FAIL=0 SKIP=0` (`TIME=07:09 (429s) AVG_PER_TEST=1.566s TESTS=274`).
- Suite 1 interp (`--run`): `LTNG_REBUILD=0 LTNG=/tmp/ltng_dev76e bash development/tests/run_tests_interp.sh` => `PASS=274 FAIL=0 SKIP=0 FALLBACKS=0` (`TIME=00:53 (53s) AVG_PER_TEST=0.193s TESTS=274`).
- Fixes: `_ltng_repeat_dyn` interpreter builtin (mirrors codegen clamp/overflow); flattened lowered `NODE_ARRAY_SET` index normalization for 4D+ `_ltng_arr_setv`; float pre/post inc/dec prefer lowered stmt-expr + narrow `%g` handler; direct lowered `_ltng_objh_field(IDENT,"field")` handling with native handle-vs-flattened-object semantics; parser-generated array/push/set object-literal schemas (`__arr_obj_`, `__push_obj_`, `__aset_obj_`, `__obj_af_`) marked as handle-backed V_OBJ for interpreter.
